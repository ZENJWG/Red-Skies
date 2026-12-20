#include "gpu/movies.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>

#include <vector>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"
#include "kernel/kernel.h"

namespace gpu::movies {
namespace {

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

// one upscaled movie file, decoded on a thread of its own in order, its own frames numbered from 1 as Bink does; at
// any frame rate (a 60 fps file made by frame interpolation: twice the Bink file's frames), picked by time
class Decoder {
public:
    ~Decoder() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    // the file's first frame and length are known, or false; seconds: the movie's length
    bool Open(const fs::path& path, uint32_t width, uint32_t height, double seconds, double bink_fps) {
        path_ = path;
        std::unique_lock<std::mutex> lock(mu_);
        thread_ = std::thread([this, width, height, seconds, bink_fps] { Run(width, height, seconds, bink_fps); });
        cv_.wait(lock, [this] { return opened_ != 0; });
        // the first frame is drawn at once: wait for it a little
        cv_.wait_for(lock, std::chrono::milliseconds(500), [this] { return opened_ < 0 || !ready_.empty(); });
        return opened_ > 0;
    }

    // the frame for want once decoded; frames before it are dropped
    bool Take(uint32_t want, uint32_t have, Frame& out) {
        std::lock_guard<std::mutex> lock(mu_);
        if (want != want_) {
            want_ = want;
            cv_.notify_all();
        }
        while (!ready_.empty() && ready_.front().number < want) ready_.pop_front();
        cv_.notify_all();
        if (want == have) return false;
        if (ready_.empty()) {
            if (want != last_miss_) empty_++, last_miss_ = want;
            return false;
        }
        if (ready_.front().number != want) {
            if (want != last_miss_) ahead_++, last_miss_ = want, ahead_by_ = ready_.front().number - want;
            return false;
        }
        out = std::move(ready_.front());
        ready_.pop_front();
        taken_++;
        return true;
    }

    // frames handed to the renderer, and the file's name, for the log
    uint32_t Taken() {
        std::lock_guard<std::mutex> lock(mu_);
        return taken_;
    }
    std::string Misses() {
        std::lock_guard<std::mutex> lock(mu_);
        char s[256];
        std::snprintf(s, sizeof(s),
                      "%u not decoded yet, %u decoder ahead (last by %u); conversion %.1f ms a frame; %u reads at %.1f ms; "
                      "%u seeks",
                      empty_, ahead_, ahead_by_, converted_ ? convert_ms_ / converted_ : 0.0, reads_,
                      reads_ ? read_ms_ / reads_ : 0.0, seeks_);
        return s;
    }
    std::string Name() const { return path_.filename().string(); }
    double Fps() const { return fps_; }  // the file's frame rate, known once Open returned true

private:
    void Run(uint32_t width, uint32_t height, double seconds, double bink_fps) {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        if (!mf) LOGW("movies: Media Foundation did not start (an N edition of Windows without the Media Feature Pack?)");
        int ok = mf && Start(width, height, seconds, bink_fps) ? 1 : -1;
        {
            std::lock_guard<std::mutex> lock(mu_);
            opened_ = ok;
        }
        cv_.notify_all();
        if (ok > 0) Loop();
        reader_.Reset();
        if (mf) MFShutdown();
        if (SUCCEEDED(co)) CoUninitialize();
    }

    bool Start(uint32_t width, uint32_t height, double seconds, double bink_fps) {
        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 1);
        if (FAILED(MFCreateSourceReaderFromURL(path_.c_str(), attrs.Get(), &reader_))) {
            LOGW("movies: %s does not open", path_.string().c_str());
            return false;
        }
        reader_->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader_->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        ComPtr<IMFMediaType> want;
        MFCreateMediaType(&want);
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        // the decoder's own NV12, converted here: the source reader's RGB conversion was too slow to keep up
        want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (FAILED(reader_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()))) {
            LOGW("movies: %s cannot be decoded to NV12 (HEVC and AV1 need Windows' HEVC or AV1 Video Extension, from "
                 "the Microsoft Store)", path_.string().c_str());
            return false;
        }
        ComPtr<IMFMediaType> got;
        reader_->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got);
        MFGetAttributeSize(got.Get(), MF_MT_FRAME_SIZE, &w_, &h_);
        UINT32 num = 0, den = 0;
        MFGetAttributeRatio(got.Get(), MF_MT_FRAME_RATE, &num, &den);
        fps_ = num && den ? double(num) / den : 30000.0 / 1001.0;
        stride_ = MFGetAttributeUINT32(got.Get(), MF_MT_DEFAULT_STRIDE, w_);
        if (fps_ < 5 || fps_ > 480) fps_ = 30000.0 / 1001.0;
        PROPVARIANT dur;
        PropVariantInit(&dur);
        double length = 0;
        if (SUCCEEDED(reader_->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &dur)))
            length = double(dur.uhVal.QuadPart) / 1e7;
        PropVariantClear(&dur);
        // the same movie, made bigger, at any frame rate: as long as the Bink file give or take a frame of either
        // (a file of another movie or cut short draws the original instead)
        bool shape = w_ >= width && h_ >= height && uint64_t(w_) * height == uint64_t(h_) * width;
        double slack = 1.0 / bink_fps + 1.0 / fps_ + 0.01;
        if (!shape || (seconds > 0 && std::abs(length - seconds) > slack)) {
            LOGR("movies: %s is %ux%u, %.3f s at %.3f fps; the movie %ux%u, %.3f s at %.3f fps: not used",
                 path_.string().c_str(), w_, h_, length, fps_, width, height, seconds, bink_fps);
            return false;
        }
        // more frames a second, more kept ready and a longer way decoded through before seeking; at most about
        // 512 MB of frames
        double ratio = std::max(1.0, fps_ / bink_fps);
        size_t frame_bytes = size_t(w_) * h_ * 4;
        keep_ = std::clamp<size_t>(size_t(std::ceil(4 * ratio)), 4, std::max<size_t>(4, (512u << 20) / frame_bytes));
        seek_gap_ = uint32_t(std::ceil(15 * ratio));
        LOGR("movies: %s, %ux%u, %.3f s at %.3f fps (%.2f frames a Bink frame), %zu frames kept ready",
             path_.filename().string().c_str(), w_, h_, length, fps_, fps_ / bink_fps, keep_);
        return true;
    }

    void Seek(uint32_t number) {
        PROPVARIANT pos;
        InitPropVariantFromInt64(int64_t(std::llround((number - 1) / fps_ * 1e7)), &pos);
        reader_->SetCurrentPosition(GUID_NULL, pos);
        PropVariantClear(&pos);
    }

    void Loop() {
        uint32_t next = 1;  // the number of the frame the reader gives next
        for (;;) {
            uint32_t want;
            {
                std::unique_lock<std::mutex> lock(mu_);
                // decode on while fewer than kAhead frames are ready, or want lies behind them
                cv_.wait(lock, [this, next] { return stop_ || ready_.size() < keep_ || Behind(next); });
                if (stop_) return;
                want = want_;
                if (want && (Behind(next) || want > next + seek_gap_)) {
                    if (seeks_ < 8) LOGR("movies: seek to %u from %u, %zu ready", want, next, ready_.size());
                    ready_.clear();
                    seeks_++;
                    Seek(want);
                    next = want;
                }
            }
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            auto r0 = std::chrono::steady_clock::now();
            HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
            {
                std::lock_guard<std::mutex> lock(mu_);
                read_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count();
                reads_++;
            }
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
                LOGW("movies: decoding %s failed", path_.filename().string().c_str());
                return;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                std::unique_lock<std::mutex> lock(mu_);
                // the movie may still seek back: wait until asked for a frame behind the end
                uint32_t end = next;
                cv_.wait(lock, [this, end] { return stop_ || Behind(end); });
                if (stop_) return;
                continue;
            }
            if (!sample) continue;
            uint32_t number = uint32_t(std::llround(double(ts) / 1e7 * fps_)) + 1;
            // a seek starts at the keyframe before want: frames before it neither count nor ask for another seek
            if (number < want) continue;
            next = number + 1;
            Frame f;
            auto t = std::chrono::steady_clock::now();
            if (!Copy(sample.Get(), f)) continue;
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
            f.number = number;
            std::lock_guard<std::mutex> lock(mu_);
            convert_ms_ += ms;
            converted_++;
            ready_.push_back(std::move(f));
            cv_.notify_all();
        }
    }

    // want lies before the oldest frame decoded, and is not the one just handed over: decode it again (mu_ held)
    bool Behind(uint32_t next) const {
        uint32_t oldest = next - uint32_t(ready_.size());
        return want_ && want_ + 1 < oldest;
    }

    // NV12 (BT.601, limited range, as FFmpeg writes it from RGB) to BGRX
    bool Copy(IMFSample* sample, Frame& f) {
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return false;
        BYTE* p = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&p, nullptr, &len))) return false;
        // the contiguous NV12 layout: luma rows of the type's stride, then the chroma plane; the plane height (the
        // frame height, or the decoder's rounded-up one) is what the length says
        size_t pitch = stride_;
        size_t rows = pitch ? len / (pitch * 3 / 2) : 0;
        bool fits = pitch >= w_ && rows >= h_;
        if (fits) {
            f.width = w_;
            f.height = h_;
            f.bgrx.resize(size_t(w_) * 4 * h_);
            const uint8_t* uv_plane = p + pitch * rows;
            for (uint32_t y = 0; y < h_; y++) {
                const uint8_t* yr = p + size_t(y) * pitch;
                const uint8_t* uv = uv_plane + size_t(y / 2) * pitch;
                uint8_t* out = &f.bgrx[size_t(y) * w_ * 4];
                for (uint32_t x = 0; x < w_; x++) {
                    int c = 298 * (int(yr[x]) - 16) + 128;
                    int d = int(uv[x & ~1u]) - 128, e = int(uv[x | 1u]) - 128;
                    auto clamp = [](int v) { return uint8_t(v < 0 ? 0 : v > 0xFF00 ? 255 : v >> 8); };
                    out[x * 4 + 0] = clamp(c + 516 * d);
                    out[x * 4 + 1] = clamp(c - 100 * d - 208 * e);
                    out[x * 4 + 2] = clamp(c + 409 * e);
                    out[x * 4 + 3] = 255;
                }
            }
        }
        buf->Unlock();
        return fits;
    }

    fs::path path_;
    ComPtr<IMFSourceReader> reader_;
    UINT32 w_ = 0, h_ = 0;
    uint32_t stride_ = 0;
    double convert_ms_ = 0;
    uint32_t converted_ = 0;
    double read_ms_ = 0;
    uint32_t reads_ = 0, seeks_ = 0;
    double fps_ = 0;
    size_t keep_ = 4;        // decoded frames kept ready
    uint32_t seek_gap_ = 15;  // further ahead than this: seek instead of decoding through
    std::thread thread_;
    std::mutex mu_;
    std::condition_variable cv_;
    int opened_ = 0;  // 1 open, -1 failed
    bool stop_ = false;
    uint32_t want_ = 0;
    std::deque<Frame> ready_;
    uint32_t taken_ = 0;
    uint32_t empty_ = 0, ahead_ = 0, ahead_by_ = 0, last_miss_ = 0;
};

// A replacement's own sound: its first audio track decoded on a thread of its own (Media Foundation, as float at its own
// rate and channels) and kept whole; mixed by the audio thread at the movie's place, resampled to the output's rate
class Sound {
public:
    ~Sound() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
    }

    // true once the track opens and decodes (waits for that a little), false without one
    bool Open(const fs::path& path) {
        path_ = path;
        std::unique_lock<std::mutex> lock(mu_);
        thread_ = std::thread([this] { Run(); });
        cv_.wait_for(lock, std::chrono::milliseconds(500), [this] { return opened_ != 0; });
        return opened_ > 0;
    }

    // adds the frames from seconds into the movie on: a jump (a seek, the start) follows the movie at once, and while
    // the movie's frame stays put (held, paused) the sound stops after a moment instead of running ahead
    void Mix(float* bins, uint32_t frames, uint32_t stride, double seconds) {
        std::lock_guard<std::mutex> lock(mu_);
        if (opened_ <= 0 || !channels_ || !rate_) return;
        const double out_rate = audio::kRate, step = double(rate_) / out_rate;
        if (seconds != last_seconds_) {
            last_seconds_ = seconds;
            still_ = 0;
        } else {
            still_ += frames;
        }
        if (still_ > uint32_t(0.25 * out_rate)) return;  // the movie stopped moving
        double target = seconds * rate_;
        // a frame lasts a thirtieth of a second while the sound moves on smoothly: only a larger gap is a jump
        if (!started_ || std::abs(pos_ - target) > 0.12 * rate_) {
            if (started_ && jumps_++ < 4)
                LOGR("movies: %s sound moved %.2f s to follow the picture", path_.filename().string().c_str(),
                     (target - pos_) / rate_);
            pos_ = target;
            started_ = true;
        }
        size_t have = samples_.size() / channels_;
        for (uint32_t i = 0; i < frames; i++, pos_ += step) {
            if (pos_ < 0) continue;
            size_t a = size_t(pos_);
            if (a + 1 >= have) break;  // not decoded yet, or its end
            float t = float(pos_ - double(a));
            const float* s0 = &samples_[a * channels_];
            const float* s1 = s0 + channels_;
            auto at = [&](uint32_t c) { return s0[c] + (s1[c] - s0[c]) * t; };
            float* o = bins + size_t(i) * stride;
            if (channels_ == 1) {
                float m = at(0);
                o[0] += m, o[1] += m;
            } else if (channels_ >= 6) {  // 5.1 in Windows' order is the bins' own
                for (uint32_t c = 0; c < 6; c++) o[c] += at(c);
            } else {
                o[0] += at(0), o[1] += at(1);
            }
        }
    }

private:
    void Run() {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        ComPtr<IMFSourceReader> reader;
        bool ok = mf && Start(reader);
        {
            std::lock_guard<std::mutex> lock(mu_);
            opened_ = ok ? 1 : -1;
        }
        cv_.notify_all();
        while (ok && !stop_) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) break;
            if (!sample) continue;
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(&buf))) continue;
            BYTE* p = nullptr;
            DWORD len = 0;
            if (FAILED(buf->Lock(&p, nullptr, &len))) continue;
            {
                std::lock_guard<std::mutex> lock(mu_);
                // where the sample belongs: a track that starts late (or a gap) is padded with silence
                size_t at = size_t(std::max<LONGLONG>(ts, 0) * rate_ / 10000000) * channels_;
                if (samples_.size() < at && at - samples_.size() < size_t(rate_) * channels_)
                    samples_.resize(at, 0.0f);
                const float* f = reinterpret_cast<const float*>(p);
                samples_.insert(samples_.end(), f, f + len / sizeof(float));
            }
            buf->Unlock();
        }
        reader.Reset();
        if (mf) MFShutdown();
        if (SUCCEEDED(co)) CoUninitialize();
    }

    bool Start(ComPtr<IMFSourceReader>& reader) {
        if (FAILED(MFCreateSourceReaderFromURL(path_.c_str(), nullptr, &reader))) return false;
        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (FAILED(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) return false;  // none
        ComPtr<IMFMediaType> want;
        MFCreateMediaType(&want);
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, want.Get()))) {
            LOGW("movies: the sound of %s cannot be decoded", path_.filename().string().c_str());
            return false;
        }
        ComPtr<IMFMediaType> got;
        reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &got);
        channels_ = MFGetAttributeUINT32(got.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0);
        rate_ = MFGetAttributeUINT32(got.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
        if (!channels_ || !rate_) return false;
        samples_.reserve(size_t(rate_) * channels_ * 120);
        LOGR("movies: %s has its own sound, %u Hz, %u channels: played instead of the movie's",
             path_.filename().string().c_str(), rate_, channels_);
        return true;
    }

    fs::path path_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    int opened_ = 0;  // 1 open, -1 none or failed
    uint32_t channels_ = 0, rate_ = 0;
    std::vector<float> samples_;  // interleaved
    double pos_ = 0, last_seconds_ = -1;
    bool started_ = false;
    uint32_t still_ = 0, jumps_ = 0;
};

// once a movie ends: how many of its frames were drawn upscaled
void Report(const std::shared_ptr<Decoder>& d, uint32_t frames) {
    if (d)
        LOGR("movies: %s ended, %u of %u frames drawn upscaled; missed: %s", d->Name().c_str(), d->Taken(), frames,
             d->Misses().c_str());
}

struct Playing {
    uint32_t bink = 0;
    std::string name;  // lower case
    double fps = 29.97;
    uint32_t width = 0, height = 0, frames = 0;
    std::shared_ptr<Decoder> decoder;  // null: no upscaled file for this movie
    std::shared_ptr<Sound> sound;      // the replacement's own sound, null: the movie's is heard
    uint32_t voices = 0;               // the movie's own sound voices
    // the clock that picks the file's frame: the Bink frame shown, and since when (a file with more frames a second
    // shows those between as the time passes, never more than one Bink frame's time past it)
    uint32_t clock_frame = 0;
    std::chrono::steady_clock::time_point clock_since;
    uint32_t want = 0;  // the file's frame for now
};

std::mutex g_mu;
Playing g_playing;

// the file name without folder and extension
std::string Stem(const std::string& path) {
    size_t slash = path.find_last_of("\\/:");
    std::string name = path.substr(slash == std::string::npos ? 0 : slash + 1);
    size_t dot = name.find_last_of('.');
    return dot == std::string::npos ? name : name.substr(0, dot);
}

}  // namespace

void Opened(uint32_t bink, const char* path, uint32_t voices) {
    Playing p;
    p.bink = bink;
    p.width = kernel::R32(bink);
    p.height = kernel::R32(bink + 4);
    uint32_t frames = p.frames = kernel::R32(bink + 8);
    std::string name = Stem(std::string(path, strnlen(path, 260)));
    for (char c : name) p.name += char(std::tolower(static_cast<unsigned char>(c)));
    // the Bink struct's FrameRate (+0x14) over FrameRateDiv (+0x18)
    uint32_t rate = kernel::R32(bink + 0x14), div = kernel::R32(bink + 0x18);
    if (rate && div && double(rate) / div > 5 && double(rate) / div < 120) p.fps = double(rate) / div;
    if (app::Get().replace_movies && !name.empty()) {
        // a file of your own first, then one the video upscaling build made (Insert > Asset packs)
        fs::path file = app::ExeDir() / "movies" / "replacement" / (name + ".mp4");
        std::error_code ec;
        if (!fs::exists(file, ec)) file = app::ExeDir() / "movies" / "replacement" / "_local" / (name + ".mp4");
        if (fs::exists(file, ec)) {
            auto d = std::make_shared<Decoder>();
            if (d->Open(file, p.width, p.height, frames / p.fps, p.fps)) p.decoder = std::move(d);
            // its sound too, when it has a track and the movie's own voices are known to be silenced
            auto snd = std::make_shared<Sound>();
            if (p.decoder && voices && snd->Open(file)) p.sound = std::move(snd);
            else if (p.decoder && !voices) LOGR("movies: %s made no sound voices of its own: its sound is kept", name.c_str());
        }
    }
    p.voices = voices;
    LOGR("movies: %s %ux%u, %u frames, %u sound voices%s%s", name.c_str(), p.width, p.height, frames, voices,
         p.decoder ? ", replaced" : "", p.sound ? " with its sound" : "");
    std::shared_ptr<Decoder> old;
    std::shared_ptr<Sound> old_sound;
    std::lock_guard<std::mutex> lock(g_mu);
    Report(g_playing.decoder, g_playing.frames);
    old = std::move(g_playing.decoder);
    old_sound = std::move(g_playing.sound);
    g_playing = std::move(p);
}

void Closed(uint32_t bink) {
    std::shared_ptr<Decoder> old;
    std::shared_ptr<Sound> old_sound;
    std::lock_guard<std::mutex> lock(g_mu);
    if (bink != g_playing.bink) return;
    Report(g_playing.decoder, g_playing.frames);
    old = std::move(g_playing.decoder);
    old_sound = std::move(g_playing.sound);
    g_playing = Playing{};
}

uint32_t SoundReplaced() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_playing.sound ? g_playing.bink : 0;
}

void MixSound(float* bins, uint32_t frames, uint32_t stride) {
    std::shared_ptr<Sound> snd;
    double seconds = 0;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (!g_playing.sound) return;
        snd = g_playing.sound;
        uint32_t frame = kernel::R32(g_playing.bink + 0xC);
        seconds = frame ? double(frame - 1) / g_playing.fps : 0.0;
    }
    snd->Mix(bins, frames, stride, seconds);
}

bool IsMovie(uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_playing.decoder && g_playing.width == width && g_playing.height == height;
}

uint32_t Shown() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_playing.bink ? kernel::R32(g_playing.bink + 0xC) : 0;
}

bool Now(std::string& name, double& seconds) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_playing.bink || g_playing.name.empty()) return false;
    uint32_t frame = kernel::R32(g_playing.bink + 0xC);
    name = g_playing.name;
    seconds = frame ? double(frame - 1) / g_playing.fps : 0.0;
    return true;
}

bool Take(uint32_t have, Frame& out) {
    std::shared_ptr<Decoder> d;
    uint32_t want = 0;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        Playing& p = g_playing;
        d = p.decoder;
        if (!d || !p.bink) return false;
        uint32_t shown = kernel::R32(p.bink + 0xC);
        auto now = std::chrono::steady_clock::now();
        if (shown != p.clock_frame) p.clock_frame = shown, p.clock_since = now;
        double fps = d->Fps();
        if (!shown) {
            p.want = 0;
        } else if (std::abs(fps - p.fps) < 0.01) {
            p.want = shown;  // frame for frame, as the Bink file
        } else {
            double past = std::chrono::duration<double>(now - p.clock_since).count();
            double t = double(shown - 1) / p.fps + std::clamp(past, 0.0, 0.98 / p.fps);
            p.want = uint32_t(std::floor(t * fps + 0.02)) + 1;
        }
        want = p.want;
    }
    return want && d->Take(want, have, out);
}

bool Current(uint32_t number) {
    std::lock_guard<std::mutex> lock(g_mu);
    const Playing& p = g_playing;
    if (!p.decoder || !p.want || !number) return false;
    // the decoder fell behind or the movie jumped by more than two Bink frames: not this one
    uint32_t slack = uint32_t(std::ceil(2 * std::max(1.0, p.decoder->Fps() / p.fps)));
    return number + slack >= p.want && number <= p.want + slack;
}

}  // namespace gpu::movies
