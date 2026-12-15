#include "gpu/texturedumper.h"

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
// mixed with this, so it loads, preloads and uploads as any pack image does
constexpr uint64_t kMaterialSalt = 0x5265645369657321ull;

// the settings as Update latched them, the render thread's
struct Latched {
    bool replacing = false;  // textures\replacement\ (custom_textures)
    bool dumping = false;
    bool sorted = false;     // texture_dump_sorted: into a folder by what the game draws with it
    uint32_t format = 0;
    bool preload_all = false;  // preload_textures: no budget, every image decoded at the listing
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
    std::unordered_set<uint64_t> hurried;  // asked by a draw while still queued for the preload: loaded at once too
    std::unordered_map<uint64_t, std::optional<Image>> loaded;  // empty: the file did not load
    uint64_t loaded_bytes = 0;  // of the images in loaded, not taken yet: the preload stops at kPreloadBudget
    std::unordered_set<uint64_t> dumped;
};

Pack g;
std::atomic<bool> g_preload_all{false};  // preload_textures, for the workers
std::atomic<size_t> g_decoding{0};       // preload jobs queued or running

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
// draw is waiting for, before the preload's and the dumps')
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
size_t ListImages(const fs::path& dir) {
    size_t added = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::path& p = it->path();
        if (it->is_directory(ec) && _wcsicmp(p.filename().c_str(), L"_maps") == 0) {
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
        // a compressed copy (.dds, such as pbrtools' --bc7) beats its PNG, which stays for editing
        if (!fresh && _wcsicmp(p.extension().c_str(), L".dds") == 0 &&
            _wcsicmp(at->second.extension().c_str(), L".png") == 0)
            at->second = p;
        added += fresh;
        g_material_maps += fresh && material;
    }
    return added;
}

void ListPack(const fs::path& dir) {
    g.files.clear();
    g_material_maps = 0;
    size_t n = ListImages(dir);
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
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> f{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (f.size() < kDdsHeaderBytes || Read32(f, 0) != kDdsMagic) return false;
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
    if (!wic) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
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

bool ReadPng(const fs::path& path, Image& img) {
    IWICImagingFactory* wic = Wic();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> bgra;
    HRESULT hr = wic ? S_OK : E_FAIL;
    if (SUCCEEDED(hr)) {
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

size_t Bytes(const Image& img) {
    size_t n = 0;
    for (const Level& l : img.levels) n += l.px.size();
    return n;
}

// images decoded ahead of their first draw, from the pack's listing on: up to this much waiting in memory, the rest
// when first drawn
constexpr uint64_t kPreloadBudget = 1536ull << 20;

void Load(uint64_t key, const fs::path& path, uint32_t revision, bool preload = false) {
    {
        std::lock_guard l(g.lock);
        if (revision != g.revision || g.loaded.count(key)) return;  // the other copy of the job got there first
    }
    if (preload) {
        std::lock_guard l(g.lock);
        if (!g_preload_all.load(std::memory_order_relaxed) && g.loaded_bytes >= kPreloadBudget) {  // later: on draw
            g.asked.erase(key);
            return;
        }
    }
    Image img;
    bool dds = _wcsicmp(path.extension().c_str(), L".dds") == 0;
    bool ok = dds ? ReadDds(path, img) : ReadPng(path, img);
    // a BC texture's top level is whole blocks
    if (ok && !Uncompressed(img.format) && ((img.width | img.height) & 3)) ok = false;
    // a material map without alpha has no metal: its alpha 0, not the opaque 1 the decoder gives (a BC1 file's is
    // read as 0 by its view, D3D12Backend::BindMaterialMap)
    if (ok && !dds && MaterialMap(path) && !PngHasAlpha(path))
        for (Level& lv : img.levels)
            for (size_t i = 3; i < lv.px.size(); i += 4) lv.px[i] = 0;
    if (ok) {
        AddMipmaps(img);
    } else {
        LOGE("texture pack: %s did not load", Utf8(path).c_str());
    }
    std::lock_guard l(g.lock);
    if (revision != g.revision) return;
    if (g.loaded.count(key)) return;  // decoded twice (hurried): the first kept
    if (ok) {
        g.loaded_bytes += Bytes(img);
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
    Latched now{s.custom_textures, s.dump_textures, s.texture_dump_sorted, s.texture_dump_format, s.preload_textures};
    if (now == g.set) return false;
    g_preload_all.store(now.preload_all, std::memory_order_relaxed);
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
    if (!g.changed || now - *g.changed < kSettle) return false;
    g.changed.reset();
    ListPack(g.pack_dir);
    std::vector<std::pair<uint64_t, fs::path>> preload;
    {
        std::lock_guard l(g.lock);
        g.revision++;
        g.asked.clear();
        g.hurried.clear();
        g.loaded.clear();
        g.loaded_bytes = 0;
        // every image decoded now, in the background, so it is ready by its first draw instead of the original
        // showing until it loads; smaller images first (the most of them for the time)
        for (const auto& [key, path] : g.files) {
            g.asked.insert(key);
            preload.emplace_back(key, path);
        }
    }
    std::sort(preload.begin(), preload.end(), [](const auto& a, const auto& b) {
        std::error_code ea, eb;
        return fs::file_size(a.second, ea) < fs::file_size(b.second, eb);
    });
    const uint32_t revision = g.revision;
    g_decoding.fetch_add(preload.size());
    for (auto& [key, path] : preload)
        Post([key, path, revision] {
            // below the game's and the renderer's threads: the preload takes only spare CPU time, so play does not
            // stutter while it runs (an image a draw asks for is posted urgent and decodes at normal priority)
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
            Load(key, path, revision, true);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            g_decoding.fetch_sub(1);
        });
    if (!preload.empty()) LOGR("texture pack: decoding its %zu images in the background", preload.size());
    return true;
}

}  // namespace

bool Update() {
    bool changed = LatchSettings();
    bool reloaded = g.set.replacing && UpdatePackFiles();
    if (changed || reloaded) g.generation++;
    return reloaded;
}

uint32_t Generation() { return g.generation; }

bool TakeDecoded(uint64_t& key, Image& out) {
    std::lock_guard l(g.lock);
    for (auto it = g.loaded.begin(); it != g.loaded.end(); ++it) {
        if (!it->second) continue;  // a file that did not load: Take answers None for it
        key = it->first;
        out = std::move(*it->second);
        g.loaded_bytes -= std::min<uint64_t>(g.loaded_bytes, Bytes(out));
        g.loaded.erase(it);
        return true;
    }
    return false;
}

size_t PackFiles() { return g.files.size(); }
size_t MaterialMaps() { return g.set.replacing ? g_material_maps : 0; }

uint64_t MaterialKey(uint64_t key) {
    if (!key || !g.set.replacing || !g_material_maps) return 0;
    uint64_t k = key ^ kMaterialSalt;
    return g.files.count(k) ? k : 0;
}
size_t PackDecoding() { return g_decoding.load(std::memory_order_relaxed); }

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

Lookup Take(uint64_t key, Image& out) {
    auto file = g.files.find(key);
    if (!g.set.replacing || file == g.files.end()) return Lookup::None;
    uint32_t revision = 0;
    {
        std::lock_guard l(g.lock);
        auto it = g.loaded.find(key);
        if (it != g.loaded.end()) {
            if (!it->second) return Lookup::None;
            out = std::move(*it->second);
            g.loaded_bytes -= std::min<uint64_t>(g.loaded_bytes, Bytes(out));
            g.loaded.erase(it);
            return Lookup::Ready;
        }
        revision = g.revision;
        if (!g.asked.insert(key).second) {
            // queued behind the preload: a draw wants it now
            if (!g.hurried.insert(key).second) return Lookup::Loading;
        }
    }
    Post([key, path = file->second, revision] { Load(key, path, revision); }, true);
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

}  // namespace gpu::texturedumper
