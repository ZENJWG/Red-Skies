#include "gpu/texturedumper.h"
#include "bc7enc.h"
#include "gpu/loading_texture.h"
#include "gpu/terrain_material.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#include "core/log.h"
#include "gpu/shaders.h"

using Microsoft::WRL::ComPtr;

namespace gpu::texturedumper {

namespace {

namespace fs = std::filesystem;

constexpr size_t kKeyDigits = 16;
constexpr uint32_t kMaxSide = 16384;  // D3D12's 2D texture limit
constexpr uint32_t kDumpDds = 1;      // texture_dump_format
constexpr size_t kPaletteBytes = 256 * 4;
constexpr auto kSettle = std::chrono::milliseconds(500);  // files still being copied in
constexpr uint32_t kWatchRetry = 120;  // presents between tries while the pack folder is missing
constexpr size_t kScreenDumpMax = 16384;  // textures dumped a run, at most (DumpScreen: a redrawn picture's keys)
constexpr DWORD kPackChanges = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                               FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;

using Clock = std::chrono::steady_clock;

// a material map (<name>_rs: R normal x, G normal y up, B roughness, A metallic) is listed under its texture's key
// mixed with this, so it loads and uploads as any pack image does
constexpr uint64_t kMaterialSalt = 0x5265645369657321ull;

// the settings as Update latched them, the render thread's
struct Latched {
    bool replacing = false;  // textures\replacement\ (custom_textures)
    bool dumping = false;
    bool sorted = false;     // texture_dump_sorted: into a folder by what the game draws with it
    uint32_t format = 0;
    bool local = false;
    bool materials = false, manual = false, cleanup = false;
    bool operator==(const Latched&) const = default;
};

struct Pack {
    Latched set;
    uint32_t generation = 1;
    fs::path pack_dir;
    fs::path dump_dir;
    std::unordered_map<uint64_t, fs::path> files;  // by the key in their names; written by Update alone
    HANDLE watch = INVALID_HANDLE_VALUE;           // changes under pack_dir
    uint32_t watch_tries = 0;
    std::optional<Clock::time_point> changed;      // the last change seen, not listed yet
    std::once_flag worker;
    std::mutex lock;                               // everything below
    uint32_t revision = 0;                         // a load started before the pack was listed again is dropped
    std::condition_variable wake;
    std::deque<std::function<void()>> jobs;
    std::unordered_set<uint64_t> asked;
    std::unordered_set<uint64_t> immediate;  // render-thread claims; workers must not publish duplicate images
    std::unordered_map<uint64_t, std::optional<Image>> loaded;  // empty: the file did not load
    std::unordered_set<uint64_t> dumped;
};

Pack g;
std::atomic<bool> deleteSources{false}, converting{false}, buildingTextures{false};
std::mutex statusLock;
std::string conversionStatus;
void Report(std::string msg) {
    std::lock_guard lock(statusLock);
    conversionStatus = std::move(msg);
}
std::atomic<size_t> g_decoding{0};       // on-demand jobs queued or running

// Worker

void Work() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock l(g.lock);
            g.wake.wait(l, [] { return !g.jobs.empty(); });
            job = std::move(g.jobs.front());
            g.jobs.pop_front();
        }
        job();
    }
}

// several workers: a pack of large (upscaled) images decodes in parallel. urgent: ahead of the queue (an image a
// draw is waiting for, before the dumps)
void Post(std::function<void()> job, bool urgent = false) {
    std::call_once(g.worker, [] {
        unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 2u, 6u);
        for (unsigned i = 0; i < n; i++) std::thread(Work).detach();
    });
    {
        std::lock_guard l(g.lock);
        if (urgent) g.jobs.push_front(std::move(job));
        else g.jobs.push_back(std::move(job));
    }
    g.wake.notify_one();
}

// Formats

DXGI_FORMAT UploadFormat(Host h) {
    switch (h) {
        case Host::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool Uncompressed(DXGI_FORMAT f) { return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM; }

struct LevelShape {
    uint32_t pitch;
    uint32_t rows;
};

// pitch 0: a format packs cannot use
LevelShape Shape(DXGI_FORMAT f, uint32_t w, uint32_t h) {
    uint32_t blocks_x = std::max(1u, (w + 3) / 4);
    uint32_t blocks_y = std::max(1u, (h + 3) / 4);
    switch (f) {
        case DXGI_FORMAT_BC1_UNORM: return {blocks_x * 8, blocks_y};
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC7_UNORM: return {blocks_x * 16, blocks_y};
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM: return {w * 4, h};
        default: return {0, 0};
    }
}

uint32_t FullChain(uint32_t w, uint32_t h) {
    uint32_t n = 1;
    while ((std::max(w, h) >> n) > 0) n++;
    return n;
}

// Names

// the 16 hex digit part of a name such as 256x256_0123456789abcdef_DXT1, 0 without one
uint64_t KeyInName(const std::wstring& stem) {
    size_t start = 0;
    while (start < stem.size()) {
        size_t end = std::min(stem.find(L'_', start), stem.size());
        std::wstring part = stem.substr(start, end - start);
        if (part.size() == kKeyDigits && part.find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring::npos) {
            return std::wcstoull(part.c_str(), nullptr, 16);
        }
        start = end + 1;
    }
    return 0;
}

std::string DumpName(uint64_t key, const TextureDesc& d, const char* extension) {
    char name[96];
    std::snprintf(name, sizeof(name), "%ux%u_%016llx_%s.%s", d.width, d.height, static_cast<unsigned long long>(key),
                  Format(d.format).name, extension);
    return name;
}

std::string Utf8(const fs::path& p) {
    std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

// a name's ending after its last _, lower case: rs for a material map
std::wstring Ending(const std::wstring& stem) {
    size_t at = stem.rfind(L'_');
    std::wstring e = at == std::wstring::npos ? std::wstring() : stem.substr(at + 1);
    for (wchar_t& c : e) c = towlower(c);
    return e;
}

bool MaterialMap(const fs::path& p) { return Ending(p.stem().wstring()) == L"rs"; }

size_t g_material_maps = 0;  // of g.files

// the images under dir by the key in their names; a key already listed keeps its earlier file, unless that is a
// PNG and this its DDS. A material map
// (<name>_rs) goes under its key mixed with kMaterialSalt; a map made for another game (_ps), a height map (_hs), a
// copy of a source (_src) and the separate maps a tool keeps for editing (in _maps) are no texture of their own
size_t ListImages(const fs::path& dir, bool local = false) {
    size_t added = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::path& p = it->path();
        if (it->is_directory(ec) && (_wcsicmp(p.filename().c_str(), L"_maps") == 0 || p == dir / "modern_hud" || p == dir / "_local" || p == dir / "_materials")) {
            it.disable_recursion_pending();
            continue;
        }
        bool image = _wcsicmp(p.extension().c_str(), L".dds") == 0 || _wcsicmp(p.extension().c_str(), L".png") == 0;
        if (!image) continue;
        std::wstring end = Ending(p.stem().wstring());
        if (end == L"ps" || end == L"hs" || end == L"src") continue;
        uint64_t key = KeyInName(p.stem().wstring());
        if (!key) continue;
        bool material = end == L"rs";
        auto [at, fresh] = g.files.emplace(material ? key ^ kMaterialSalt : key, p);
        // A local source overrides a manual one once. Within the same
        // source tier a supplied DDS wins regardless of directory order.
        const auto relative = local && !fresh ? at->second.lexically_relative(dir) : fs::path{};
        if (!fresh && ((!relative.empty() && *relative.begin() == "..") ||
                       (_wcsicmp(p.extension().c_str(), L".dds") == 0 &&
                        _wcsicmp(at->second.extension().c_str(), L".png") == 0)))
            at->second = p;
        added += fresh;
        g_material_maps += fresh && material;
    }
    return added;
}

void ListPack(const fs::path& dir) {
    g.files.clear();
    g_material_maps = 0;
    size_t n = g.set.manual ? ListImages(dir) : 0;
    if (g.set.manual && g.set.local) n += ListImages(dir / "_local", true);
    // Explicit HUD art takes precedence over the automatic DDS upscales.
    if (g.set.manual) n += ListImages(dir / "modern_hud", true);
    if (g.set.materials) n += ListImages(dir / "_materials", true);
    LOGR("texture pack: %zu images in %s, %zu of them material maps (_rs)", n, Utf8(dir).c_str(), g_material_maps);
}

// a PNG file whose pixels carry alpha (grey or colour with alpha, or a palette with a transparency chunk)
bool PngHasAlpha(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    uint8_t head[64] = {};
    in.read(reinterpret_cast<char*>(head), sizeof(head));
    if (in.gcount() < 26) return true;
    uint8_t type = head[25];
    if (type == 4 || type == 6) return true;
    if (type != 3) return false;
    // a palette: alpha only with a tRNS chunk, which comes before the image data
    in.clear();
    in.seekg(8);
    for (int i = 0; i < 64 && in; i++) {
        uint8_t h[8];
        in.read(reinterpret_cast<char*>(h), 8);
        if (in.gcount() < 8) break;
        uint32_t len = (uint32_t(h[0]) << 24) | (uint32_t(h[1]) << 16) | (uint32_t(h[2]) << 8) | h[3];
        if (!std::memcmp(h + 4, "tRNS", 4)) return true;
        if (!std::memcmp(h + 4, "IDAT", 4)) return false;
        in.seekg(std::streamoff(len) + 4, std::ios::cur);
    }
    return false;
}

// DDS files

constexpr uint32_t FourCC(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) | uint32_t(uint8_t(s[1])) << 8 | uint32_t(uint8_t(s[2])) << 16 |
           uint32_t(uint8_t(s[3])) << 24;
}

// "DDS " then DDS_HEADER, byte offsets from the file start; DDS_HEADER_DXT10 follows when the FourCC is DX10
constexpr uint32_t kDdsMagic = FourCC("DDS ");
constexpr size_t kDdsSize = 4;
constexpr size_t kDdsFlags = 8;
constexpr size_t kDdsHeight = 12;
constexpr size_t kDdsWidth = 16;
constexpr size_t kDdsPitch = 20;
constexpr size_t kDdsMipCount = 28;
constexpr size_t kDdsPixelSize = 76;
constexpr size_t kDdsPixelFlags = 80;
constexpr size_t kDdsFourCC = 84;
constexpr size_t kDdsBitCount = 88;
constexpr size_t kDdsRedMask = 92;
constexpr size_t kDdsGreenMask = 96;
constexpr size_t kDdsBlueMask = 100;
constexpr size_t kDdsAlphaMask = 104;
constexpr size_t kDdsCaps = 108;
constexpr size_t kDdsHeaderBytes = 128;
constexpr size_t kDx10Format = 128;
constexpr size_t kDx10HeaderBytes = 148;

// DDS_HEADER field values
constexpr uint32_t kDdsHeaderSize = 124;
constexpr uint32_t kDdsPixelFormatSize = 32;
constexpr uint32_t kDdsdRequired = 0x1007;  // caps, height, width, pixel format
constexpr uint32_t kDdsdPitch = 0x8;
constexpr uint32_t kDdsdMipCount = 0x20000;
constexpr uint32_t kDdsdLinearSize = 0x80000;
constexpr uint32_t kDdpfAlphaPixels = 0x1;
constexpr uint32_t kDdpfFourCC = 0x4;
constexpr uint32_t kDdpfRgb = 0x40;
constexpr uint32_t kCapsComplex = 0x8;
constexpr uint32_t kCapsTexture = 0x1000;
constexpr uint32_t kCapsMipmap = 0x400000;
constexpr uint32_t kRedOfBgra = 0x00FF0000;
constexpr uint32_t kGreenMask = 0x0000FF00;
constexpr uint32_t kBlueOfBgra = 0x000000FF;
constexpr uint32_t kRedOfRgba = 0x000000FF;
constexpr uint32_t kAlphaMask = 0xFF000000;

uint32_t Read32(const std::vector<uint8_t>& b, size_t at) {
    uint32_t v;
    std::memcpy(&v, &b[at], 4);
    return v;
}

void Write32(std::vector<uint8_t>& b, size_t at, uint32_t v) { std::memcpy(&b[at], &v, 4); }

// data: where level 0 starts
DXGI_FORMAT DdsFormat(const std::vector<uint8_t>& f, size_t& data) {
    data = kDdsHeaderBytes;
    uint32_t flags = Read32(f, kDdsPixelFlags);
    uint32_t cc = Read32(f, kDdsFourCC);
    if (flags & kDdpfFourCC) {
        if (cc == FourCC("DXT1")) return DXGI_FORMAT_BC1_UNORM;
        if (cc == FourCC("DXT3")) return DXGI_FORMAT_BC2_UNORM;
        if (cc == FourCC("DXT5")) return DXGI_FORMAT_BC3_UNORM;
        if (cc != FourCC("DX10") || f.size() < kDx10HeaderBytes) return DXGI_FORMAT_UNKNOWN;
        data = kDx10HeaderBytes;
        auto dx10 = DXGI_FORMAT(Read32(f, kDx10Format));
        return Shape(dx10, 1, 1).pitch ? dx10 : DXGI_FORMAT_UNKNOWN;
    }
    if (!(flags & kDdpfRgb) || Read32(f, kDdsBitCount) != 32) return DXGI_FORMAT_UNKNOWN;
    uint32_t red = Read32(f, kDdsRedMask);
    if (red == kRedOfBgra) return DXGI_FORMAT_B8G8R8A8_UNORM;
    return red == kRedOfRgba ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_UNKNOWN;
}

// X8R8G8B8 and the like: alpha bytes left undefined
void MakeOpaque(Image& img) {
    for (Level& l : img.levels) {
        for (size_t i = 3; i < l.px.size(); i += 4) l.px[i] = 0xFF;
    }
}

bool ReadDds(const fs::path& path, Image& img) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff bytes = in.tellg();
    if (bytes < std::streamoff(kDdsHeaderBytes) || bytes > 2ll * 1024 * 1024 * 1024) return false;
    std::vector<uint8_t> f(static_cast<size_t>(bytes));
    if (!in.seekg(0).read(reinterpret_cast<char*>(f.data()), f.size()) || Read32(f, 0) != kDdsMagic) return false;
    size_t at = 0;
    img.format = DdsFormat(f, at);
    img.width = Read32(f, kDdsWidth);
    img.height = Read32(f, kDdsHeight);
    if (img.format == DXGI_FORMAT_UNKNOWN || !img.width || !img.height) return false;
    if (img.width > kMaxSide || img.height > kMaxSide) return false;
    uint32_t mips = Read32(f, kDdsFlags) & kDdsdMipCount ? Read32(f, kDdsMipCount) : 1;
    uint32_t levels = std::clamp(mips, 1u, FullChain(img.width, img.height));
    for (uint32_t l = 0; l < levels; l++) {
        LevelShape s = Shape(img.format, std::max(img.width >> l, 1u), std::max(img.height >> l, 1u));
        size_t bytes = size_t(s.pitch) * s.rows;
        if (at + bytes > f.size()) break;  // short file: the levels it holds
        img.levels.push_back({std::vector<uint8_t>(f.begin() + at, f.begin() + at + bytes), s.pitch});
        at += bytes;
    }
    uint32_t flags = Read32(f, kDdsPixelFlags);
    if (!(flags & kDdpfFourCC) && !(flags & kDdpfAlphaPixels)) MakeOpaque(img);
    return !img.levels.empty();
}

std::vector<uint8_t> DdsHeader(const Image& img) {
    std::vector<uint8_t> h(kDdsHeaderBytes);
    bool bc = !Uncompressed(img.format);
    uint32_t levels = uint32_t(img.levels.size());
    const Level& top = img.levels[0];
    Write32(h, 0, kDdsMagic);
    Write32(h, kDdsSize, kDdsHeaderSize);
    Write32(h, kDdsFlags, kDdsdRequired | kDdsdMipCount | (bc ? kDdsdLinearSize : kDdsdPitch));
    Write32(h, kDdsHeight, img.height);
    Write32(h, kDdsWidth, img.width);
    Write32(h, kDdsPitch, bc ? uint32_t(top.px.size()) : top.pitch);
    Write32(h, kDdsMipCount, levels);
    Write32(h, kDdsPixelSize, kDdsPixelFormatSize);
    Write32(h, kDdsCaps, kCapsTexture | (levels > 1 ? kCapsComplex | kCapsMipmap : 0));
    if (bc) {
        if (img.format == DXGI_FORMAT_BC7_UNORM) {
            h.resize(kDx10HeaderBytes);
            Write32(h, kDdsPixelFlags, kDdpfFourCC);
            Write32(h, kDdsFourCC, FourCC("DX10"));
            Write32(h, kDx10Format, DXGI_FORMAT_BC7_UNORM);
            Write32(h, kDx10Format + 4, 3);  // TEXTURE2D
            Write32(h, kDx10Format + 12, 1); // array size
            return h;
        }
        uint32_t cc = FourCC("DXT1");
        if (img.format == DXGI_FORMAT_BC2_UNORM) cc = FourCC("DXT3");
        if (img.format == DXGI_FORMAT_BC3_UNORM) cc = FourCC("DXT5");
        Write32(h, kDdsPixelFlags, kDdpfFourCC);
        Write32(h, kDdsFourCC, cc);
        return h;
    }
    Write32(h, kDdsPixelFlags, kDdpfRgb | kDdpfAlphaPixels);
    Write32(h, kDdsBitCount, 32);
    Write32(h, kDdsRedMask, kRedOfBgra);
    Write32(h, kDdsGreenMask, kGreenMask);
    Write32(h, kDdsBlueMask, kBlueOfBgra);
    Write32(h, kDdsAlphaMask, kAlphaMask);
    return h;
}

void WriteDds(const fs::path& path, const Image& img) {
    std::error_code ec;
    if (fs::exists(path, ec)) return;
    std::ofstream out(path, std::ios::binary);
    std::vector<uint8_t> header = DdsHeader(img);
    out.write(reinterpret_cast<const char*>(header.data()), std::streamsize(header.size()));
    for (const Level& l : img.levels) {
        out.write(reinterpret_cast<const char*>(l.px.data()), std::streamsize(l.px.size()));
    }
    if (!out) LOGE("texture dump: %s not written", Utf8(path).c_str());
}

// PNG and other WIC files

IWICImagingFactory* Wic() {
    thread_local ComPtr<IWICImagingFactory> wic;  // each worker's own
    if (!wic) {
        // COM on this thread first (the render thread decodes the viewers' textures): already set up is fine
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    }
    return wic.Get();
}

// level 0 as BGRA: WIC's DDS decoder unpacks the BC formats
HRESULT LevelZeroBitmap(IWICImagingFactory* wic, const Image& img, std::vector<uint8_t>& dds,
                        ComPtr<IWICBitmapSource>& out) {
    const Level& top = img.levels[0];
    if (Uncompressed(img.format)) {
        ComPtr<IWICBitmap> bitmap;
        HRESULT hr = wic->CreateBitmapFromMemory(img.width, img.height, GUID_WICPixelFormat32bppBGRA, top.pitch,
                                                 UINT(top.px.size()), const_cast<BYTE*>(top.px.data()), &bitmap);
        out = bitmap;
        return hr;
    }
    Image first{img.format, img.width, img.height, {top}};
    dds = DdsHeader(first);
    dds.insert(dds.end(), top.px.begin(), top.px.end());
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(dds.data(), DWORD(dds.size()));
    if (SUCCEEDED(hr)) {
        hr = wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &out);
    return hr;
}

// false when it could not be written whole (an existing file is left as it is and counts as written)
bool WritePng(const fs::path& path, const Image& img, bool rgb = false) {
    std::error_code ec;
    if (fs::exists(path, ec)) return true;
    IWICImagingFactory* wic = Wic();
    std::vector<uint8_t> dds;  // the source reads it until the frame is written
    ComPtr<IWICBitmapSource> bgra;
    ComPtr<IWICStream> file;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = rgb ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
    HRESULT hr = wic ? LevelZeroBitmap(wic, img, dds, bgra) : E_FAIL;
    if (SUCCEEDED(hr) && rgb) {
        ComPtr<IWICBitmapSource> bgr;
        hr = WICConvertBitmapSource(GUID_WICPixelFormat24bppBGR, bgra.Get(), &bgr);
        if (SUCCEEDED(hr)) bgra = bgr;
    }
    if (SUCCEEDED(hr)) hr = wic->CreateStream(&file);
    if (SUCCEEDED(hr)) hr = file->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(file.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(img.width, img.height);
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(bgra.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    if (FAILED(hr)) LOGE("texture dump: %s not written (0x%08lx)", Utf8(path).c_str(), static_cast<unsigned long>(hr));
    return SUCCEEDED(hr);
}

bool ReadPng(const fs::path& path, Image& img, IWICImagingFactory* factory = nullptr,
             std::vector<uint8_t>* source = nullptr) {
    IWICImagingFactory* wic = factory ? factory : Wic();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> bgra;
    HRESULT hr = wic ? S_OK : E_FAIL;
    ComPtr<IWICStream> stream;
    if (SUCCEEDED(hr) && source) {
        hr = wic->CreateStream(&stream);
        if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(source->data(), DWORD(source->size()));
        if (SUCCEEDED(hr)) hr = wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    } else if (SUCCEEDED(hr)) {
        hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                            &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &bgra);
    UINT w = 0;
    UINT h = 0;
    if (SUCCEEDED(hr)) hr = bgra->GetSize(&w, &h);
    if (FAILED(hr) || !w || !h || w > kMaxSide || h > kMaxSide) return false;
    Level top{std::vector<uint8_t>(size_t(w) * h * 4), w * 4};
    if (FAILED(bgra->CopyPixels(nullptr, top.pitch, UINT(top.px.size()), top.px.data()))) return false;
    img.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    img.width = w;
    img.height = h;
    img.levels.push_back(std::move(top));
    return true;
}

// Mipmaps

// one 2x2 box of src, its far row and column clamped to the level's edge
void AverageBox(const Level& src, uint32_t w, uint32_t h, uint32_t x, uint32_t y, uint8_t* out) {
    const uint8_t* row0 = &src.px[size_t(y * 2) * src.pitch];
    const uint8_t* row1 = &src.px[size_t(std::min(y * 2 + 1, h - 1)) * src.pitch];
    uint32_t x0 = x * 2 * 4;
    uint32_t x1 = std::min(x * 2 + 1, w - 1) * 4;
    for (uint32_t c = 0; c < 4; c++) {
        uint32_t sum = row0[x0 + c] + row0[x1 + c] + row1[x0 + c] + row1[x1 + c];
        out[c] = uint8_t((sum + 2) / 4);
    }
}

// a level with only level 0 gets a box filtered chain, so a bigger image does not shimmer at a distance
void AddMipmaps(Image& img) {
    if (img.levels.size() > 1 || !Uncompressed(img.format)) return;
    uint32_t w = img.width;
    uint32_t h = img.height;
    while (w > 1 || h > 1) {
        uint32_t half_w = std::max(w / 2, 1u);
        uint32_t half_h = std::max(h / 2, 1u);
        Level next{std::vector<uint8_t>(size_t(half_w) * half_h * 4), half_w * 4};
        for (uint32_t y = 0; y < half_h; y++) {
            uint8_t* row = &next.px[size_t(y) * next.pitch];
            for (uint32_t x = 0; x < half_w; x++) AverageBox(img.levels.back(), w, h, x, y, row + x * 4);
        }
        img.levels.push_back(std::move(next));
        w = half_w;
        h = half_h;
    }
}

// Loading

// Compress each mip independently, repeating edge pixels for the last partial
// blocks. WIC hands us BGRA, while the encoder takes straight RGBA. A batch
// conversion (the texture build, Convert PNGs) spreads each level's block rows
// over the CPU's cores: each block is encoded on its own, so the result is the
// same. Textures loaded while playing stay on their one worker thread.
void CompressBc7(Image& img, bool material, bool parallel = false) {
    static std::once_flag init;
    std::call_once(init, bc7enc_compress_block_init);
    bc7enc_compress_block_params settings{};
    bc7enc_compress_block_params_init(&settings);
    settings.m_max_partitions = 16;
    if (material) bc7enc_compress_block_params_init_linear_weights(&settings);
    uint32_t w = img.width, h = img.height;
    for (auto& level : img.levels) {
        const auto shape = Shape(DXGI_FORMAT_BC7_UNORM, w, h);
        Level output{std::vector<uint8_t>(size_t(shape.pitch) * shape.rows), shape.pitch};
        const uint32_t rows = (h + 3) / 4;
        auto encode = [&](uint32_t first, uint32_t step) {
        for (uint32_t y = first * 4; y < h; y += 4 * step) {
            for (uint32_t x = 0; x < w; x += 4) {
                color_rgba block[16];
                for (uint32_t j = 0; j < 4; ++j) {
                    const auto* row = level.px.data() + size_t(std::min(y + j, h - 1)) * level.pitch;
                    for (uint32_t i = 0; i < 4; ++i) {
                        const auto* px = row + 4 * std::min(x + i, w - 1);
                        block[4*j+i] = {{px[2], px[1], px[0], px[3]}};
                    }
                }
                auto* dst = output.px.data() + size_t(y / 4) * shape.pitch + (x / 4) * BC7ENC_BLOCK_SIZE;
                bc7enc_compress_block(dst, block, &settings);
            }
        }
        };
        const uint32_t workers = parallel ? std::min(rows, std::max(1u, std::thread::hardware_concurrency() - 1)) : 1;
        if (workers <= 1 || size_t(w) * h < 256 * 256) {
            encode(0, 1);
        } else {
            std::vector<std::thread> pool;
            for (uint32_t t = 1; t < workers; t++) pool.emplace_back(encode, t, workers);
            encode(0, workers);
            for (auto& t : pool) t.join();
        }
        level = std::move(output);
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    img.format = DXGI_FORMAT_BC7_UNORM;
}

bool VerifiedDds(const fs::path& dds, const Image& img) {
    Image check;
    if (!ReadDds(dds, check) || check.format != img.format ||
        check.width != img.width || check.height != img.height ||
        check.levels.size() != img.levels.size()) return false;
    for (size_t i = 0; i < img.levels.size(); ++i)
        if (check.levels[i].px != img.levels[i].px) return false;
    return true;
}

bool SaveBc7(const fs::path& path, const Image& img, bool replace, bool verify = false) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    fs::path tmp = path;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    const auto header = DdsHeader(img);
    out.write(reinterpret_cast<const char*>(header.data()), header.size());
    for (const auto& level : img.levels)
        out.write(reinterpret_cast<const char*>(level.px.data()), level.px.size());
    out.close();
    if (out && (!verify || VerifiedDds(tmp, img)) &&
        MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0)))
        return true;
    fs::remove(tmp, ec);
    return false;
}

// Never follow a junction out of the replacement tree during cleanup.
bool DirectFile(fs::path path) {
    const auto root = app::ExeDir();
    while (!path.empty() && path != root) {
        if (GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) return false;
        auto parent = path.parent_path();
        if (parent == path) return false;
        path = parent;
    }
    return path == root;
}

// Recheck the original bytes under a write/delete exclusion and delete that
// exact file by handle. An editor may have saved a new PNG during encoding.
bool RemoveOriginal(const fs::path& path, const std::vector<uint8_t>& source) {
    if (source.empty() || !DirectFile(path)) return false;
    // WIC decodes the first frame. Preserve animated originals.
    for (size_t at = 8; at + 12 <= source.size();) {
        const auto* chunk = source.data() + at;
        if (!std::memcmp(chunk + 4, "acTL", 4)) return false;
        if (!std::memcmp(chunk + 4, "IDAT", 4)) break;
        at += 12ull + (uint32_t(chunk[0]) << 24) + (chunk[1] << 16) + (chunk[2] << 8) + chunk[3];
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart == int64_t(source.size());
    uint8_t buffer[16384];
    for (size_t pos = 0; ok && pos < source.size(); pos += sizeof(buffer)) {
        DWORD got = 0, n = DWORD(std::min(sizeof(buffer), source.size() - pos));
        ok = ReadFile(file, buffer, n, &got, nullptr) && got == n &&
             !std::memcmp(buffer, source.data() + pos, n);
    }
    FILE_DISPOSITION_INFO disposition{TRUE};
    ok = ok && SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    CloseHandle(file);
    return ok;
}

bool Publish(const fs::path& png, const Image& img, const std::vector<uint8_t>& source, bool cleanup) {
    auto dds = png;
    dds.replace_extension(".dds");
    if (!DirectFile(png)) return false;
    std::error_code ec;
    if (!fs::exists(dds, ec) && !SaveBc7(dds, img, false)) return false;
    if (!DirectFile(dds) || !VerifiedDds(dds, img)) return false;
    return !cleanup || RemoveOriginal(png, source);
}

// Only explicit game asset rebuilds update matching files in generated.
// Match by basename, including custom subfolders, without following links.
using GeneratedMatches = std::unordered_map<std::wstring, std::unordered_set<fs::path>>;

std::wstring StemKey(const fs::path& file) {
    auto name = file.stem().wstring();
    for (auto& c : name) c = std::towlower(c);
    return name;
}

bool RefreshGenerated(const fs::path& png, const Image& img, const std::vector<uint8_t>& source, bool cleanup) {
    auto dds = png;
    dds.replace_extension(".dds");
    if (!DirectFile(png.parent_path()) || !SaveBc7(dds, img, true, true)) return false;
    // DDS-only installations stay DDS-only. Replace retained PNGs atomically.
    std::error_code ec;
    if (!fs::exists(png, ec)) return !ec;
    if (!DirectFile(png)) return false;
    auto tmp = png;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L".part";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(source.data()), source.size());
    out.close();
    if (!out || !MoveFileExW(tmp.c_str(), png.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return !cleanup || RemoveOriginal(png, source);
}

bool ReadPackImage(uint64_t key, const fs::path& path, Image& img, IWICImagingFactory* factory = nullptr,
                   bool batch = false, bool removeSources = false, const GeneratedMatches* matches = nullptr) {
    const bool cleanup = batch ? removeSources : deleteSources.load();
    const bool dds = _wcsicmp(path.extension().c_str(), L".dds") == 0;
    // Keep generated line art lossless and editable across rebuilds.
    const bool hud = path.parent_path().filename() == "modern_hud";
    const bool material = MaterialMap(path);
    fs::path cache;
    std::vector<uint8_t> source;
    if (!dds && !hud) {
        // Hash the same bytes WIC decodes. Editing or replacing a PNG cannot
        // revive an old DDS even if the editor preserves timestamps.
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) {
            // A converter may have finished before the next folder rescan.
            auto sibling = path;
            sibling.replace_extension(".dds");
            std::error_code ec;
            return !batch && fs::is_regular_file(sibling, ec) && ReadPackImage(key, sibling, img, factory);
        }
        const std::streamoff bytes = file.tellg();
        if (bytes > 0 && bytes <= (512ll << 20)) {
            source.resize(size_t(bytes));
            if (!file.seekg(0).read(reinterpret_cast<char*>(source.data()), bytes)) return false;
            constexpr uint8_t pngMagic[] = {137, 80, 78, 71, 13, 10, 26, 10};
            if (source.size() < sizeof(pngMagic) || std::memcmp(source.data(), pngMagic, sizeof(pngMagic))) return false;
            char name[48];
            std::snprintf(name, sizeof(name), "%016llx%s.dds",
                          static_cast<unsigned long long>(Hash(source.data(), source.size())), material ? "_rs" : "");
            cache = app::ExeDir() / "textures" / "cache" / "bc7-v1" / name;
            Image hit;
            if (!batch && !cleanup && ReadDds(cache, hit) && hit.format == DXGI_FORMAT_BC7_UNORM &&
                !((hit.width | hit.height) & 3) && hit.levels.size() == FullChain(hit.width, hit.height)) {
                img = std::move(hit);
                return true;
            }
        }
    }
    if (batch && source.empty()) return false;
    bool ok = dds ? ReadDds(path, img) : ReadPng(path, img, factory, source.empty() ? nullptr : &source);
    if (ok && img.format == DXGI_FORMAT_BC7_UNORM && img.width == 1024 && img.height == 1024 &&
        img.levels.size() > 1 && terrain::DamagedMip(key)) {
        const auto& mip = img.levels[1].px;
        if (Hash(mip.data(), mip.size()) == terrain::DamagedMip(key)) {
            LOGR("terrain: damaged replacement mip for %016llx, using native texture chain",
                 static_cast<unsigned long long>(key));
            return false;
        }
    }
    // a BC texture's top level is whole blocks
    if (ok && !Uncompressed(img.format) && ((img.width | img.height) & 3)) ok = false;
    // a material map's channels are data, never colour: one saved as sRGB (some exporters tag every DDS so) would be
    // decoded on sampling, its normals bent to one side and its roughness and metal darkened. The same bytes, read
    // linear
    if (ok && material) {
        switch (img.format) {
            case DXGI_FORMAT_BC1_UNORM_SRGB: img.format = DXGI_FORMAT_BC1_UNORM; break;
            case DXGI_FORMAT_BC2_UNORM_SRGB: img.format = DXGI_FORMAT_BC2_UNORM; break;
            case DXGI_FORMAT_BC3_UNORM_SRGB: img.format = DXGI_FORMAT_BC3_UNORM; break;
            case DXGI_FORMAT_BC7_UNORM_SRGB: img.format = DXGI_FORMAT_BC7_UNORM; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: img.format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: img.format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
            default: break;
        }
    }
    // a material map without alpha has no metal: its alpha 0, not the opaque 1 the decoder gives (a BC1 file's is
    // read as 0 by its view, D3D12Backend::BindMaterialMap)
    if (ok && !dds && material && !PngHasAlpha(path))
        for (Level& lv : img.levels)
            for (size_t i = 3; i < lv.px.size(); i += 4) lv.px[i] = 0;
    if (ok) {
        if (batch && ((img.width | img.height) & 3)) {
            const auto w = (img.width + 3) & ~3u, h = (img.height + 3) & ~3u;
            Level aligned{{}, w * 4};
            if (!ScaleBgra(img.levels.front().px, img.width, img.height, aligned.px, w, h)) return false;
            img.width = w;
            img.height = h;
            img.levels[0] = std::move(aligned);
        }
        AddMipmaps(img);
        if (!dds && !cache.empty() && !((img.width | img.height) & 3)) {
            if (!factory) {
                CompressBc7(img, material, batch);
                if (batch) {
                    if (matches) {
                        auto it = matches->find(StemKey(path));
                        if (it != matches->end()) {
                            for (const auto& target : it->second)
                                if (!RefreshGenerated(target, img, source, cleanup)) return false;
                        }
                    }
                    return Publish(path, img, source, cleanup);
                }
                if (!cleanup || !deleteSources || buildingTextures || converting || !Publish(path, img, source, true))
                    SaveBc7(cache, img, true);
            } else {
                // The immediate loading-picture path runs on the render thread.
                // Show its PNG now and let a worker prepare the next use.
                Post([key, path] {
                    Image prepared;
                    ReadPackImage(key, path, prepared);
                });
            }
        }
    } else {
        LOGE("texture pack: %s did not load", Utf8(path).c_str());
    }
    return ok;
}

void Load(uint64_t key, const fs::path& path, uint32_t revision) {
    {
        std::lock_guard l(g.lock);
        if (revision != g.revision || g.immediate.count(key)) return;
    }
    Image img;
    bool ok = ReadPackImage(key, path, img);
    std::lock_guard l(g.lock);
    if (revision != g.revision || g.immediate.count(key)) return;
    if (ok) {
        g.loaded[key] = std::move(img);
    } else {
        g.loaded[key] = std::nullopt;
    }
}

Image Decode(const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    Image img;
    img.format = UploadFormat(Format(d.format).host);
    img.width = d.width;
    img.height = d.height;
    img.levels.resize(d.levels);
    for (uint32_t l = 0; l < d.levels; l++) {
        Level& level = img.levels[l];
        DecodeLevel(d, l, 0, guest, palette, level.px, level.pitch);
    }
    return img;
}

// the settings into g.set; false when none changed
bool LatchSettings() {
    const app::Settings& s = app::Get();
    bool materials = s.local_materials && s.material_maps && !s.normal_only;
    Latched now{s.custom_textures || materials, s.dump_textures, s.texture_dump_sorted, s.texture_dump_format,
                s.local_textures, materials, s.custom_textures, s.delete_source_pngs};
    if (now == g.set) return false;
    deleteSources = now.cleanup;
    g.set = now;
    fs::path root = app::ExeDir() / "textures";
    g.pack_dir = root / "replacement";
    std::error_code made;
    if (now.replacing) fs::create_directories(g.pack_dir, made);  // watched for changes, so it must exist
    g.changed = Clock::time_point{};  // listed again with the new choice of packs
    if (now.dumping) {
        g.dump_dir = root / "dumps";
        std::error_code ec;
        fs::create_directories(g.dump_dir, ec);
        fs::create_directories(g.pack_dir, ec);  // ready for the edited images
        if (now.sorted)
            for (DumpKind k : {DumpKind::World, DumpKind::Particles, DumpKind::Hud, DumpKind::Menus})
                fs::create_directories(g.dump_dir / DumpFolder(k), ec);
        LOGR("texture dump: %s into %s%s", now.format == kDumpDds ? "DDS" : "PNG", Utf8(g.dump_dir).c_str(),
             now.sorted ? ", sorted into particles, hud, menus and world" : "");
    }
    // a texture dumped in the other format is dumped again
    std::lock_guard l(g.lock);
    g.dumped.clear();
    return true;
}

// the pack folder's change handle, tried again now and then while the folder is missing; once made the pack is
// listed at once
void EnsureWatch() {
    if (g.watch != INVALID_HANDLE_VALUE || g.watch_tries++ % kWatchRetry) return;
    g.watch = FindFirstChangeNotificationW(g.pack_dir.c_str(), TRUE, kPackChanges);
    if (g.watch != INVALID_HANDLE_VALUE) g.changed = Clock::time_point{};
}

void NoteFolderChange(Clock::time_point now) {
    if (g.watch == INVALID_HANDLE_VALUE || WaitForSingleObject(g.watch, 0) != WAIT_OBJECT_0) return;
    g.changed = now;
    if (FindNextChangeNotification(g.watch)) return;
    FindCloseChangeNotification(g.watch);  // the folder went away
    g.watch = INVALID_HANDLE_VALUE;
}

// lists the pack once its folder is watched, then again once its files changed and settled; true when listed
bool UpdatePackFiles() {
    Clock::time_point now = Clock::now();
    EnsureWatch();
    NoteFolderChange(now);
    // Coalesce the batch's sibling writes and PNG removals into one refresh.
    if (!g.changed || now - *g.changed < kSettle || ((buildingTextures || converting) && *g.changed != Clock::time_point{})) return false;
    g.changed.reset();
    ListPack(g.pack_dir);
    std::lock_guard l(g.lock);
    ++g.revision;
    g.asked.clear();
    g.immediate.clear();
    g.loaded.clear();
    return true;
}

}  // namespace

void SetTextureBuildActive(bool active) { buildingTextures = active; }
bool ConversionBusy() { return converting.load(); }
std::string ConversionStatus() {
    std::lock_guard lock(statusLock);
    return conversionStatus;
}

void ConvertFolder(const fs::path& dir, bool removeSources) {
    if (converting.exchange(true)) return;
    Report("Finding PNGs...");
    Post([dir, removeSources] {
        size_t converted = 0, skipped = 0;
        std::error_code ec;
        fs::create_directories(dir, ec);
        std::vector<fs::path> files;
        if (!ec && DirectFile(dir)) {
            for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                const auto& p = it->path();
                if (GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (p.filename() == "modern_hud" && it->is_directory(ec)) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (!_wcsicmp(p.extension().c_str(), L".png") && it->is_regular_file(ec)) files.push_back(p);
            }
        } else ++skipped;
        GeneratedMatches matches;
        const auto generated = dir.parent_path() / "generated";
        if ((dir.filename() == "_local" || dir.filename() == "_materials") && DirectFile(generated)) {
            std::error_code scan;
            for (fs::recursive_directory_iterator it(generated, scan), end; !scan && it != end; it.increment(scan)) {
                auto p = it->path();
                if (GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (!it->is_regular_file(scan)) continue;
                const auto ext = p.extension();
                if (_wcsicmp(ext.c_str(), L".png") && _wcsicmp(ext.c_str(), L".dds")) continue;
                p.replace_extension(".png");
                matches[StemKey(p)].insert(p);
            }
            if (scan) ++skipped;
        }
        for (const auto& path : files) {
            Report("BC7 DDS " + std::to_string(converted + skipped + 1) + "/" + std::to_string(files.size()));
            Image img;
            if (ReadPackImage(0, path, img, nullptr, true, removeSources, &matches)) ++converted;
            else {
                ++skipped;
                LOGR("BC7: skipped conversion or cleanup for %s", Utf8(path).c_str());
            }
        }
        Report("BC7 DDS ready: " + std::to_string(converted) + "   Skipped: " + std::to_string(skipped + !!ec));
        converting = false;
    });
}

bool Update() {
    bool changed = LatchSettings();
    bool reloaded = g.set.replacing && UpdatePackFiles();
    if (changed || reloaded) g.generation++;
    // A loading picture can be requested on the last gameplay frame.
    // Queue its disk read now. Keep the immediate first-draw fallback if
    // the game gets there before the worker, including after a pack reload.
    if (reloaded) {
        for (const auto& [key, path] : g.files) {
            if (!LoadingPicture(key)) continue;
            Image pending;
            Take(key, pending, false);
        }
    }
    return reloaded;
}

uint32_t Generation() { return g.generation; }

size_t PackFiles() { return g.files.size(); }
size_t MaterialMaps() { return g.set.replacing ? g_material_maps : 0; }

uint64_t MaterialKey(uint64_t key) {
    if (!key || !g.set.replacing || !g_material_maps) return 0;
    uint64_t k = key ^ kMaterialSalt;
    return g.files.count(k) ? k : 0;
}
size_t PackDecoding() { return g_decoding.load(std::memory_order_acquire); }

bool Replacing() { return g.set.replacing && !g.files.empty(); }

uint64_t Key(const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest, const uint32_t* palette) {
    if (!Replacing() && !g.set.dumping) return 0;
    // cube maps, volumes and depth stay the console's. Linear ones are movie frames and the game's own copies, and the
    // fonts and menu images the game loads itself: keyed for the pack (which may replace those), dumped by DumpScreen
    // once they hold still, not here (a movie would dump every frame)
    if (d.cube || d.depth > 1 || (d.linear && !Replacing()) || UploadFormat(fi.host) == DXGI_FORMAT_UNKNOWN) return 0;
    return KeyOf(d, guest, palette);
}

uint64_t KeyOf(const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    uint32_t shape[] = {d.format, d.width, d.height};
    uint64_t key = Hash(guest, LevelSize(d, 0), Hash(shape, sizeof(shape)));
    if (palette) key = Hash(palette, kPaletteBytes, key);
    return key ? key : 1;
}

std::string NameOf(uint64_t key, const TextureDesc& d) { return DumpName(key, d, "png"); }

bool DecodeBgra(const TextureDesc& d, const uint8_t* guest, std::vector<uint8_t>& bgra) {
    if (UploadFormat(Format(d.format).host) == DXGI_FORMAT_UNKNOWN) return false;
    TextureDesc one = d;
    one.levels = 1;
    Image img = Decode(one, guest, nullptr);
    IWICImagingFactory* wic = Wic();
    std::vector<uint8_t> dds;
    ComPtr<IWICBitmapSource> src;
    if (!wic || FAILED(LevelZeroBitmap(wic, img, dds, src))) return false;
    bgra.resize(size_t(d.width) * d.height * 4);
    return SUCCEEDED(src->CopyPixels(nullptr, d.width * 4, UINT(bgra.size()), bgra.data()));
}

bool ReadBgra(const fs::path& path, std::vector<uint8_t>& bgra, uint32_t& w, uint32_t& h) {
    Image img;
    if (!ReadPng(path, img)) return false;
    w = img.width;
    h = img.height;
    bgra = std::move(img.levels[0].px);
    return true;
}

namespace {
bool WriteWhole(const fs::path& path, const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, bool rgb) {
    Image img{DXGI_FORMAT_B8G8R8A8_UNORM, w, h, {Level{bgra, w * 4}}};
    // written under another name and renamed when whole: a cut-short write never has the final name
    fs::path part = path;
    part += "." + std::to_string(GetCurrentProcessId()) + "." + std::to_string(GetCurrentThreadId()) + ".part";
    std::error_code ec;
    fs::remove(part, ec);
    bool ok = false;
    {
        ok = WritePng(part, img, rgb);  // the encoder and stream are released before the rename
    }
    if (ok) fs::rename(part, path, ec);
    if (!ok || ec) {
        fs::remove(part, ec);
        return false;
    }
    return true;
}
}  // namespace

bool WriteBgra(const fs::path& path, const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h) {
    return WriteWhole(path, bgra, w, h, false);
}


bool ScaleBgra(const std::vector<uint8_t>& in, uint32_t w, uint32_t h, std::vector<uint8_t>& out, uint32_t w2,
               uint32_t h2) {
    IWICImagingFactory* wic = Wic();
    ComPtr<IWICBitmap> bitmap;
    ComPtr<IWICBitmapScaler> scaler;
    HRESULT hr = wic ? wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA, w * 4, UINT(in.size()),
                                                   const_cast<BYTE*>(in.data()), &bitmap)
                     : E_FAIL;
    if (SUCCEEDED(hr)) hr = wic->CreateBitmapScaler(&scaler);
    if (SUCCEEDED(hr)) hr = scaler->Initialize(bitmap.Get(), w2, h2, WICBitmapInterpolationModeHighQualityCubic);
    out.resize(size_t(w2) * h2 * 4);
    if (SUCCEEDED(hr)) hr = scaler->CopyPixels(nullptr, w2 * 4, UINT(out.size()), out.data());
    return SUCCEEDED(hr);
}

DumpKind g_dump_kind = DumpKind::World;  // the render thread's
std::mutex g_record_lock;                // categories.txt, appended by the workers

void SetDumpKind(DumpKind kind) { g_dump_kind = kind; }

const char* DumpFolder(DumpKind kind) {
    switch (kind) {
        case DumpKind::Particles: return "particles";
        case DumpKind::Hud: return "hud";
        case DumpKind::Menus: return "menus";
        default: return "world";
    }
}

// where a dumped texture goes: its kind's folder when sorted, noted in the record for the launcher's dump
fs::path DumpPath(const std::string& name, const char*& folder) {
    folder = g.set.sorted ? DumpFolder(g_dump_kind) : nullptr;
    return folder ? g.dump_dir / folder / name : g.dump_dir / name;
}

void Record(const fs::path& dir, const std::string& name, const char* folder) {
    if (!folder) return;
    std::lock_guard l(g_record_lock);
    std::ofstream(dir / kDumpRecord, std::ios::app) << name << "\t" << folder << "\n";
}

void Dump(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    if (!key || !g.set.dumping || d.linear || g.files.count(key)) return;
    {
        std::lock_guard l(g.lock);
        if (!g.dumped.insert(key).second) return;
    }
    bool dds = g.set.format == kDumpDds;
    const char* folder = nullptr;
    std::string name = DumpName(key, d, dds ? "dds" : "png");
    fs::path path = DumpPath(name, folder);
    Post([path, dds, dir = g.dump_dir, name = DumpName(key, d, "png"), folder, img = Decode(d, guest, palette)] {
        if (dds) {
            WriteDds(path, img);
        } else {
            WritePng(path, img);
        }
        Record(dir, name, folder);
    });
}

bool DumpingScreen() { return g.set.dumping; }

void DumpScreen(const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    if (!g.set.dumping || !d.linear || d.cube || d.depth > 1 ||
        UploadFormat(Format(d.format).host) == DXGI_FORMAT_UNKNOWN)
        return;
    if (d.width < 4 || d.height < 4 || d.width > 4096 || d.height > 4096) return;
    uint64_t key = KeyOf(d, guest, palette);
    if (g.files.count(key)) return;  // the pack already draws it
    {
        std::lock_guard l(g.lock);
        if (g.dumped.size() >= kScreenDumpMax || !g.dumped.insert(key).second) return;
    }
    TextureDesc one = d;
    one.levels = 1;
    const char* folder = nullptr;
    std::string name = DumpName(key, d, "png");
    fs::path path = DumpPath(name, folder);
    Post([path, dir = g.dump_dir, name, folder, img = Decode(one, guest, palette)] {
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            WritePng(path, img);
            Record(dir, name, folder);
        }
    });
}

Lookup Take(uint64_t key, Image& out, bool immediate) {
    auto file = g.files.find(key);
    if (!g.set.replacing || file == g.files.end()) return Lookup::None;
    uint32_t revision = 0;
    {
        std::lock_guard l(g.lock);
        auto it = g.loaded.find(key);
        if (it != g.loaded.end()) {
            if (!it->second) return Lookup::None;
            out = std::move(*it->second);
            g.loaded.erase(it);
            return Lookup::Ready;
        }
        revision = g.revision;
        if (immediate) {
            if (!g.immediate.insert(key).second) return Lookup::None;
            g.asked.insert(key);
        } else if (!g.asked.insert(key).second) return Lookup::Loading;
    }
    if (immediate) {
        // A loading screen may be drawn once and held while the guest blocks. Decode the matched
        // image now, without waiting on the async queue. Only this calling thread owns its COM factory.
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool ok = false;
        if (SUCCEEDED(co) || co == RPC_E_CHANGED_MODE) {
            ComPtr<IWICImagingFactory> factory;
            const bool dds = _wcsicmp(file->second.extension().c_str(), L".dds") == 0;
            if (dds || SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                                  IID_PPV_ARGS(&factory))))
                ok = ReadPackImage(key, file->second, out, factory.Get());
        }
        if (SUCCEEDED(co)) CoUninitialize();
        return ok ? Lookup::Ready : Lookup::None;
    }
    ++g_decoding;
    Post([key, path = file->second, revision] {
        Load(key, path, revision);
        --g_decoding;
    }, true);
    return Lookup::Loading;
}

void WritePngAsync(std::filesystem::path path, std::vector<uint8_t> bgra, uint32_t w, uint32_t h, void (*done)(bool)) {
    std::thread([path = std::move(path), px = std::move(bgra), w, h, done] {
        // a factory of this thread's own: Wic() belongs to the dump worker
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool ok = false;
        {
            ComPtr<IWICImagingFactory> wic;
            ComPtr<IWICStream> file;
            ComPtr<IWICBitmapEncoder> encoder;
            ComPtr<IWICBitmapFrameEncode> frame;
            WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
            HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
            if (SUCCEEDED(hr)) hr = wic->CreateStream(&file);
            if (SUCCEEDED(hr)) hr = file->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
            if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
            if (SUCCEEDED(hr)) hr = encoder->Initialize(file.Get(), WICBitmapEncoderNoCache);
            if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
            if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
            if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
            if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
            if (SUCCEEDED(hr)) {
                hr = frame->WritePixels(h, w * 4, UINT(px.size()), const_cast<BYTE*>(px.data()));
            }
            if (SUCCEEDED(hr)) hr = frame->Commit();
            if (SUCCEEDED(hr)) hr = encoder->Commit();
            ok = SUCCEEDED(hr);
            if (ok) LOGR("screenshot: %s", Utf8(path).c_str());
            else LOGE("screenshot: %s not written (0x%08lx)", Utf8(path).c_str(), static_cast<unsigned long>(hr));
        }
        if (SUCCEEDED(co)) CoUninitialize();
        if (done) done(ok);
    }).detach();
}

namespace {
uint32_t Crc32(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c;
}
uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void PutBe32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}
// WIC's PNG with a cICP chunk after its IHDR, and no gAMA, cHRM, sRGB or iCCP, which would contradict it; empty if the
// file is not as expected
std::vector<uint8_t> WithCicp(const uint8_t* png, size_t n) {
    static const uint8_t kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (n < 33 || std::memcmp(png, kSig, 8) != 0 || std::memcmp(png + 12, "IHDR", 4) != 0) return {};
    std::vector<uint8_t> out(png, png + 33);  // the signature and IHDR (13 bytes of data)
    const uint8_t cicp[8] = {'c', 'I', 'C', 'P', 9, 16, 0, 1};  // BT.2020, SMPTE ST 2084 (PQ), RGB, full range
    PutBe32(out, 4);
    out.insert(out.end(), cicp, cicp + 8);
    PutBe32(out, Crc32(cicp, 8) ^ 0xFFFFFFFFu);
    for (size_t at = 33; at + 12 <= n;) {
        const size_t len = Be32(png + at);
        if (at + 12 + len > n) return {};
        const uint8_t* type = png + at + 4;
        const bool drop = !std::memcmp(type, "gAMA", 4) || !std::memcmp(type, "cHRM", 4) ||
                          !std::memcmp(type, "sRGB", 4) || !std::memcmp(type, "iCCP", 4);
        if (!drop) out.insert(out.end(), png + at, png + at + 12 + len);
        at += 12 + len;
    }
    return out;
}
}  // namespace

void WriteHdrPngAsync(std::filesystem::path path, std::vector<uint16_t> rgb16, uint32_t w, uint32_t h,
                      void (*done)(bool)) {
    std::thread([path = std::move(path), px = std::move(rgb16), w, h, done] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool ok = false;
        {
            ComPtr<IWICImagingFactory> wic;
            ComPtr<IStream> memory;
            ComPtr<IWICStream> stream;
            ComPtr<IWICBitmapEncoder> encoder;
            ComPtr<IWICBitmapFrameEncode> frame;
            WICPixelFormatGUID format = GUID_WICPixelFormat48bppRGB;
            HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
            if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &memory);
            if (SUCCEEDED(hr)) hr = wic->CreateStream(&stream);
            if (SUCCEEDED(hr)) hr = stream->InitializeFromIStream(memory.Get());
            if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
            if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
            if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
            if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
            if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
            if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
            if (SUCCEEDED(hr) && format != GUID_WICPixelFormat48bppRGB) hr = WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
            if (SUCCEEDED(hr)) {
                hr = frame->WritePixels(h, w * 6, UINT(px.size() * 2),
                                        reinterpret_cast<BYTE*>(const_cast<uint16_t*>(px.data())));
            }
            if (SUCCEEDED(hr)) hr = frame->Commit();
            if (SUCCEEDED(hr)) hr = encoder->Commit();
            HGLOBAL mem = nullptr;
            if (SUCCEEDED(hr)) hr = GetHGlobalFromStream(memory.Get(), &mem);
            std::vector<uint8_t> file;
            if (SUCCEEDED(hr)) {
                STATSTG st{};
                hr = memory->Stat(&st, STATFLAG_NONAME);
                const uint8_t* p = SUCCEEDED(hr) ? static_cast<const uint8_t*>(GlobalLock(mem)) : nullptr;
                if (p) {
                    file = WithCicp(p, size_t(st.cbSize.QuadPart));
                    GlobalUnlock(mem);
                }
                if (file.empty() && SUCCEEDED(hr)) hr = E_UNEXPECTED;
            }
            if (SUCCEEDED(hr)) {
                std::ofstream f(path, std::ios::binary);
                f.write(reinterpret_cast<const char*>(file.data()), std::streamsize(file.size()));
                f.close();
                if (!f) hr = E_FAIL;
            }
            ok = SUCCEEDED(hr);
            if (ok) LOGR("screenshot: %s (HDR: 16-bit, Rec. 2020, PQ)", Utf8(path).c_str());
            else LOGE("screenshot: %s not written (0x%08lx)", Utf8(path).c_str(), static_cast<unsigned long>(hr));
        }
        if (SUCCEEDED(co)) CoUninitialize();
        if (done) done(ok);
    }).detach();
}

namespace {
uint16_t Half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    x &= 0x7FFFFFFFu;
    if (x >= 0x477FE000u) return uint16_t(sign | 0x7BFFu);  // past the largest half (65504): held at it
    if (x < 0x38800000u) {                                     // under the smallest normal half: in steps of 2^-24
        float a;
        std::memcpy(&a, &x, 4);
        return uint16_t(sign | uint32_t(std::lround(a * 16777216.0f)));
    }
    x += 0xC8000000u;                    // the exponent rebiased (127 to 15)
    x += 0x0FFFu + ((x >> 13) & 1u);     // rounded to the nearest, ties to even
    return uint16_t(sign | (x >> 13));
}
}  // namespace

void WriteHdrJxrAsync(std::filesystem::path path, std::vector<uint16_t> rgb16, uint32_t w, uint32_t h,
                      void (*done)(bool)) {
    std::thread([path = std::move(path), px = std::move(rgb16), w, h, done] {
        // PQ to nits (a table of the 65536 codes), Rec. 2020 to Rec. 709 (out of its gamut: below 0, as scRGB keeps)
        std::vector<float> eotf(65536);
        for (uint32_t i = 0; i < 65536; i++) {
            const double m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
            const double p = std::pow(i / 65535.0, 1.0 / m2);
            eotf[i] = float(10000.0 * std::pow(std::max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1) / 80.0);
        }
        std::vector<uint16_t> half(size_t(w) * h * 4);
        for (size_t i = 0, n = size_t(w) * h; i < n; i++) {
            const float r = eotf[px[i * 3]], g = eotf[px[i * 3 + 1]], b = eotf[px[i * 3 + 2]];
            half[i * 4 + 0] = Half(1.660491f * r - 0.587641f * g - 0.072850f * b);
            half[i * 4 + 1] = Half(-0.124550f * r + 1.132900f * g - 0.008349f * b);
            half[i * 4 + 2] = Half(-0.018151f * r - 0.100579f * g + 1.118730f * b);
            half[i * 4 + 3] = 0x3C00u;  // 1
        }
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool ok = false;
        {
            ComPtr<IWICImagingFactory> wic;
            ComPtr<IWICStream> file;
            ComPtr<IWICBitmapEncoder> encoder;
            ComPtr<IWICBitmapFrameEncode> frame;
            ComPtr<IPropertyBag2> props;
            WICPixelFormatGUID format = GUID_WICPixelFormat64bppRGBAHalf;
            HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
            if (SUCCEEDED(hr)) hr = wic->CreateStream(&file);
            if (SUCCEEDED(hr)) hr = file->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
            if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatWmp, nullptr, &encoder);
            if (SUCCEEDED(hr)) hr = encoder->Initialize(file.Get(), WICBitmapEncoderNoCache);
            if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, &props);
            if (SUCCEEDED(hr) && props) {
                PROPBAG2 option{};
                option.pstrName = const_cast<LPOLESTR>(L"Lossless");
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_BOOL;
                v.boolVal = VARIANT_TRUE;
                hr = props->Write(1, &option, &v);
            }
            if (SUCCEEDED(hr)) hr = frame->Initialize(props.Get());
            if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
            if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
            if (SUCCEEDED(hr) && format != GUID_WICPixelFormat64bppRGBAHalf) hr = WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
            if (SUCCEEDED(hr)) {
                hr = frame->WritePixels(h, w * 8, UINT(half.size() * 2), reinterpret_cast<BYTE*>(half.data()));
            }
            if (SUCCEEDED(hr)) hr = frame->Commit();
            if (SUCCEEDED(hr)) hr = encoder->Commit();
            ok = SUCCEEDED(hr);
            if (ok) LOGR("screenshot: %s (HDR: lossless JPEG XR, scRGB)", Utf8(path).c_str());
            else LOGE("screenshot: %s not written (0x%08lx)", Utf8(path).c_str(), static_cast<unsigned long>(hr));
        }
        if (SUCCEEDED(co)) CoUninitialize();
        if (done) done(ok);
    }).detach();
}

}  // namespace gpu::texturedumper
