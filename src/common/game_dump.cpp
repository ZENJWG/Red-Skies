#include "game_dump.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_set>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/texture.h"
#include "gpu/texturedumper.h"
#include "kernel/disc.h"
#include "download.h"

namespace fs = std::filesystem;

namespace game_dump {
namespace {

// the tools, pinned: a changed file is refused
struct Tool {
    const char* url;
    const char* sha256;
    const char* folder;     // under tools\ beside the exe
    const wchar_t* member;  // what to unpack, empty for everything
    const char* exe;        // the program, from the folder
    const char* what;
};
const Tool kFfmpeg = {
    "https://github.com/GyanD/codexffmpeg/releases/download/9.1/ffmpeg-9.1-essentials_build.zip",
    "b9bbbb3acece000cbeec994f856649354e52c773807841e78908374b24d658fd", "ffmpeg",
    L"ffmpeg-9.1-essentials_build/bin/ffmpeg.exe", "ffmpeg-9.1-essentials_build/bin/ffmpeg.exe", "FFmpeg (119 MB)"};


// the folders with the game's videos: its Bink cutscenes. The disc's XMV trailers (videos\) are left out: only the
// disc's demo launcher (cdx.xbe) plays them, never the game, so a copy of them could not be played in their place
struct Folder {
    const char* name;
    const char* ext;
};
const Folder kFolders[] = {{"bink1", ".bik"}, {"bink2", ".bik"}};


fs::path TexOut() { return app::ExeDir() / "textures" / (std::wcsstr(GetCommandLineW(), L"--dump-local-textures") ? "local-source" : "dumps"); }
// --dump-local-videos (the video upscaling build, tools/refine.py): lossless copies the build reads, apart from dumps
fs::path MovieOut() { return app::ExeDir() / "movies" / (std::wcsstr(GetCommandLineW(), L"--dump-local-videos") ? "local-source" : "dumps"); }
fs::path Work() { return app::ExeDir() / "movies" / ("dump-work-" + std::to_string(GetCurrentProcessId())); }
fs::path Tools() { return app::ExeDir() / "tools"; }
fs::path DoneFile() { return TexOut() / "game-dump.txt"; }
constexpr const char* kDoneLine = "4: bundle textures as PNG, Bink cutscenes as H.264, HEVC or AV1 and AAC 256k, frame for frame";

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// a line for whoever started the step (stdout)
void Print(const char* line) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) {
        DWORD n;
        WriteFile(out, line, DWORD(std::strlen(line)), &n, nullptr);
        WriteFile(out, "\n", 1, &n, nullptr);
    }
}

// a message: printed and logged
void Say(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    LOGR("game dump: %s", line);
    Print(line);
}

// the share of the whole run the current part fills: progress lines are scaled into it
double g_base = 0, g_span = 1;

// a progress line; the log gets each new text once, not every step of it
void SayProgress(double f, const char* fmt, ...) {
    f = g_base + g_span * std::clamp(f, 0.0, 1.0);
    char text[400], line[440];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    static std::string logged;
    std::string what = text;
    if (what.rfind("Downloading", 0) == 0) what = what.substr(0, what.find(':'));
    else if (what.rfind("Writing texture ", 0) == 0) what = "Writing textures";  // the count goes to the UI only
    if (what != logged) {
        logged = what;
        LOGR("game dump: %s", text);
    }
    std::snprintf(line, sizeof line, "progress %.3f %s", std::clamp(f, 0.0, 1.0), text);
    Print(line);
}

// one of the game's movies, from the disc image or the game folder
struct Movie {
    std::string name;  // file name without its extension, as the disc has it
    std::string ext;   // .bik
    uint32_t frames = 0, fps_num = 30000, fps_den = 1001, width = 640, height = 480;
    const kernel::Disc::Entry* entry = nullptr;  // on the disc
    fs::path file;                                // in a folder
};

struct Game {
    std::unique_ptr<kernel::Disc> disc;
    std::vector<Movie> movies;
    std::string error;
};

// the Bink header: frames at +8, width +0x14, height +0x18, frame rate as dividend +0x1C / divider +0x20
void ReadHeader(const uint8_t* h, Movie& m) {
    auto u32 = [&](int at) { return uint32_t(h[at]) | uint32_t(h[at + 1]) << 8 | uint32_t(h[at + 2]) << 16 | uint32_t(h[at + 3]) << 24; };
    m.frames = u32(8);
    if (u32(0x14) && u32(0x14) <= 4096 && u32(0x18) && u32(0x18) <= 4096) m.width = u32(0x14), m.height = u32(0x18);
    if (u32(0x1C) && u32(0x20)) m.fps_num = u32(0x1C), m.fps_den = u32(0x20);
}

// the game as chosen: a disc image, or the folder of the extracted game (picked as the folder or its default.xbe)
fs::path GamePath() {
    fs::path path = app::Get().game_path.empty()
                        ? app::DefaultGamePath()
                        : fs::path(reinterpret_cast<const char8_t*>(app::Get().game_path.c_str()));
    if (Lower(path.extension().string()) == ".xbe") path = path.parent_path();
    return path;
}

Game FindMovies(fs::path path = GamePath()) {
    Game g;
    std::error_code ec;
    if (path.empty() || !fs::exists(path, ec)) {
        g.error = "The game was not found: choose your disc image or game folder first.";
        return g;
    }
    if (fs::is_regular_file(path, ec)) {
        g.disc = std::make_unique<kernel::Disc>();
        if (!g.disc->Open(path, g.error)) return g;
        for (const Folder& folder : kFolders) {
            const kernel::Disc::Entry* dir = g.disc->Find(folder.name);
            if (!dir) continue;
            for (const auto& e : dir->children) {
                if (e.dir || e.name.size() < 5 || Lower(e.name.substr(e.name.size() - 4)) != folder.ext) continue;
                Movie m;
                m.name = e.name.substr(0, e.name.size() - 4);
                m.ext = folder.ext;
                m.entry = &e;
                uint8_t h[0x24] = {};
                g.disc->Read(e, 0, h, sizeof h);
                if (m.ext == ".bik") ReadHeader(h, m);
                g.movies.push_back(m);
            }
        }
    } else {
        for (const Folder& folder : kFolders) {
            for (auto& e : fs::directory_iterator(path / folder.name, ec)) {
                if (!e.is_regular_file() || Lower(e.path().extension().string()) != folder.ext) continue;
                Movie m;
                m.name = e.path().stem().string();
                m.ext = folder.ext;
                m.file = e.path();
                uint8_t h[0x24] = {};
                std::ifstream(m.file, std::ios::binary).read(reinterpret_cast<char*>(h), sizeof h);
                if (m.ext == ".bik") ReadHeader(h, m);
                g.movies.push_back(m);
            }
        }
    }
    if (g.movies.empty()) g.error = "No cutscenes were found in the game (bink1 and bink2 folders).";
    return g;
}

// a program run hidden at low priority, its output thrown away; killed with this process (job object)
bool RunTool(const fs::path& exe, const std::wstring& args, const fs::path& cwd) {
    static HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (j) SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li);
        return j;
    }();
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};  // inherited by the tool
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdInput = nullptr;
    si.hStdOutput = nul;
    si.hStdError = nul;
    PROCESS_INFORMATION pi{};
    bool ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_SUSPENDED, nullptr,
                             cwd.wstring().c_str(), &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) return false;
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
    return w;
}

std::wstring Q(const fs::path& p) { return L"\"" + p.wstring() + L"\""; }

// the tool's program, downloaded and unpacked first when missing; empty with the reason said
fs::path GetTool(const Tool& t, double at, double span) {
    fs::path dir = Tools() / t.folder, exe = dir / t.exe;
    std::error_code ec;
    if (fs::exists(exe, ec)) return exe;
    fs::path zip = Tools() / (std::string(t.folder) + ".zip");
    std::string err;
    int last = -1;
    bool ok = download::Download(t.url, zip, t.sha256, [&](uint64_t got, uint64_t total) {
        int pct = total ? int(got * 100 / total) : 0;
        if (pct / 5 != last / 5) {
            last = pct;
            SayProgress(at + span * pct / 100.0, "Downloading %s: %d%%", t.what, pct);
        }
    }, err);
    if (!ok) {
        Say("Could not download %s: %s.", t.what, err.c_str());
        return {};
    }
    ok = download::Unpack(zip, dir, t.member);
    fs::remove(zip, ec);
    if (!ok || !fs::exists(exe, ec)) {
        Say("Could not unpack %s.", t.what);
        return {};
    }
    return exe;
}

// the movie's Bink file where FFmpeg can read it: the folder's own, or copied off the disc into the work folder
bool BinkFile(const Game& g, const Movie& m, fs::path& out) {
    if (!m.entry) {
        out = m.file;
        return true;
    }
    out = Work() / (m.name + m.ext);
    std::ofstream f(out, std::ios::binary | std::ios::trunc);
    std::vector<char> buf(1 << 20);
    for (uint64_t pos = 0; pos < m.entry->size;) {
        uint32_t n = g.disc->Read(*m.entry, pos, buf.data(), uint32_t(buf.size()));
        if (!n) break;
        f.write(buf.data(), n);
        pos += n;
    }
    return bool(f) && f.tellp() == std::streamoff(m.entry->size);
}


// a texture entry in a bundle (the root *.bin files): <u32 2><u32 name bytes><name .tga/.dds NUL><u32 total><u16 w><u16 h><u16 mips>
// <u8><u32 game format><u32 level 0 bytes><levels...>
struct GameTexture {
    std::string name;
    gpu::TextureDesc desc;
    std::vector<uint8_t> level0;
    uint64_t key = 0;
};

// the game's format codes as the console's (the keys of 775 dumps match): DXT1, DXT5, R5G6B5, X8R8G8B8, A8R8G8B8
uint32_t XboxFormat(uint32_t game) {
    switch (game) {
        case 1: return 0x0C;
        case 5: return 0x0F;
        case 14: return 0x05;
        case 15: return 0x07;
        case 16: return 0x06;
        default: return 0;  // the palette (P8) textures are left as they are
    }
}

bool NameChar(uint8_t c) {
    return std::isalnum(c) || c == '_' || c == '-' || c == '!' || c == '@' || c == ' ' || c == '.';
}

void ParseBundle(const std::vector<uint8_t>& d, std::vector<GameTexture>& out, std::set<uint64_t>& seen,
                 bool keep = true, std::vector<gpu::TextureDesc>* layouts = nullptr,
                 const std::unordered_set<uint64_t>* want = nullptr) {
    auto u16 = [&](size_t at) { return uint32_t(d[at]) | uint32_t(d[at + 1]) << 8; };
    auto u32 = [&](size_t at) { return u16(at) | u16(at + 2) << 16; };
    for (size_t i = 0; i + 8 < d.size(); i++) {
        if (d[i] != 2 || d[i + 1] || d[i + 2] || d[i + 3] || d[i + 5] || d[i + 6] || d[i + 7]) continue;
        size_t n = d[i + 4], name = i + 8, head = name + n;
        if (n < 6 || n > 0x50 || head + 19 > d.size() || d[head - 1] != 0) continue;
        bool ok = true;
        for (size_t c = name; c + 1 < head && ok; c++) ok = NameChar(d[c]);
        if (!ok) continue;
        std::string nm(reinterpret_cast<const char*>(&d[name]), n - 1);
        std::string ext = Lower(nm.substr(nm.size() - 4));
        if (ext != ".tga" && ext != ".dds") continue;
        uint32_t w = u16(head + 4), h = u16(head + 6), fmt = u32(head + 11), size = u32(head + 15);
        gpu::TextureDesc desc;
        desc.format = XboxFormat(fmt);
        desc.width = w;
        desc.height = h;
        size_t data = head + 19;
        if (!desc.format || !w || !h || w > 4096 || h > 4096 || (w & (w - 1)) || (h & (h - 1)) ||
            gpu::LevelSize(desc, 0) != size || data + size > d.size())
            continue;
        if (layouts) {
            // Only ordinary DXT chains. Packed flags, palettes and cube faces
            // retain the renderer's normal allocation path.
            desc.levels = u16(head + 8);
            if ((fmt == 1 || fmt == 5) && !d[head + 10] && desc.levels && desc.levels <= 13 &&
                w >= 4 && h >= 4 && (std::max(w, h) >> (desc.levels - 1)))
                layouts->push_back(desc);
            i = data + size - 1;
            continue;
        }
        GameTexture t;
        t.name = nm;
        t.desc = desc;
        t.key = gpu::texturedumper::KeyOf(desc, &d[data]);
        i = data + size - 1;
        if (want && !want->count(t.key)) continue;  // only those asked for (the viewers')
        if (!seen.insert(t.key).second) continue;
        if (keep) t.level0.assign(d.begin() + data, d.begin() + data + size);
        out.push_back(std::move(t));
    }
}

// each bundle of the game (root *.bin, and airplanes.zip, whose members are stored uncompressed so its models read in
// place): fn(name, bytes). False and error set if the game could not be read
template <class Fn>
bool ForEachBundle(std::string& error, Fn fn, fs::path path = GamePath()) {
    std::error_code ec;
    if (path.empty() || !fs::exists(path, ec)) {
        error = "The game was not found: choose your disc image or game folder first.";
        return false;
    }
    auto wanted = [](const std::string& name) {
        const std::string l = Lower(name), ext = Lower(fs::path(name).extension().string());
        return ext == ".bin" || (ext == ".zip" && l.rfind("airplanes", 0) == 0);
    };
    std::vector<uint8_t> data;
    if (fs::is_regular_file(path, ec)) {
        kernel::Disc disc;
        if (!disc.Open(path, error)) return false;
        const kernel::Disc::Entry* root = disc.Find("");
        for (const auto& e : root ? root->children : std::vector<kernel::Disc::Entry>{}) {
            if (e.dir || !wanted(e.name)) continue;
            if (!disc.Load(e.name, data) || data.size() != e.size) {
                error = "Could not read " + e.name + " from the disc image.";
                return false;
            }
            fn(e.name, data);
        }
        return true;
    }
    for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& p = it->path();
        if (!it->is_regular_file() || !wanted(p.filename().string())) continue;
        std::ifstream f(p, std::ios::binary);
        data.assign(std::istreambuf_iterator<char>(f), {});
        fn(p.filename().string(), data);
    }
    if (ec) error = "Could not list the game folder.";
    return !ec;
}

// a texture's name as the models name it: lower case, without .tga or .dds and a trailing ~a
std::string TextureStem(std::string n) {
    n = Lower(n);
    if (n.size() > 4 && (n.ends_with(".tga") || n.ends_with(".dds"))) n.resize(n.size() - 4);
    if (n.ends_with("~a")) n.resize(n.size() - 2);
    return n;
}

bool TexChar(uint8_t c) { return std::isalnum(c) || c == '_' || c == '-' || c == '!' || c == '~' || c == '.' || c == ' '; }

bool TexExt(const uint8_t* e) {  // ".tga" or ".dds", any case, then a NUL
    auto lo = [](uint8_t c) { return char(std::tolower(c)); };
    if (e[0] != '.' || e[4] != 0) return false;
    const char a = lo(e[1]), b = lo(e[2]), c = lo(e[3]);
    return (a == 't' && b == 'g' && c == 'a') || (a == 'd' && b == 'd' && c == 's');
}

// the model sections of one bundle, as tools/build_rock_pack.py and build_model_details.py read them: a model record
// (<u32 1><u32 name bytes><name.x[|...]\0><u32 size> then Model_Root), in it each section after its texture names:
// <u16 vertices><32 bytes each: xyz, a packed normal, four short2><float the UV scale>...<an optional tangent stream>
// <u16 list indices><list><FFFF or 0000><u16 strip indices><strip>. Its key is meshpack::Original::Identify's
void ParseModels(const std::vector<uint8_t>& d, std::map<uint64_t, size_t>& index, std::vector<gpu::GameModelData>& out,
                 const std::map<std::string, uint64_t>& tex_keys) {
    auto u16 = [](const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8; };
    auto u32 = [&](const uint8_t* p) { return u16(p) | u16(p + 2) << 16; };
    const size_t size = d.size();
    for (size_t i = 0; i + 16 < size; i++) {
        if (d[i] != 1 || d[i + 1] || d[i + 2] || d[i + 3] || d[i + 5] || d[i + 6] || d[i + 7]) continue;
        const size_t L = d[i + 4];
        if (L < 3 || i + 8 + L + 4 > size || d[i + 8 + L - 1]) continue;
        std::string name(reinterpret_cast<const char*>(&d[i + 8]), L - 1);
        bool ok = true;
        for (char c : name) ok = ok && c >= 0x20 && c <= 0x7e;
        if (!ok) continue;
        std::string base = Lower(name.substr(0, name.find('|')));
        if (base.size() < 3 || !base.ends_with(".x")) continue;
        const size_t start = i + 8 + L + 4;
        if (start + 47 > size || std::memcmp(&d[start + 36], "Model_Root\0", 11)) continue;
        const size_t msize = u32(&d[start - 4]);
        if (start + msize > size) continue;
        const uint8_t* raw = &d[start];
        const size_t rn = msize;
        // each texture name ending a run of name characters; its section's stream after it
        size_t from = 0;
        for (size_t e = 0; e + 5 <= rn; e++) {
            if (!TexExt(raw + e)) continue;
            size_t s0 = e;
            while (s0 > from && TexChar(raw[s0 - 1])) s0--;
            const size_t p = e + 5;
            from = p;
            if (s0 == e || p + 2 > rn) continue;
            const uint32_t nv = u16(raw + p);
            size_t q = p + 2 + size_t(nv) * 32 + 17;
            if (nv < 3 || q + 2 > rn) continue;
            if (raw[q - 1] == 1) {
                if (u16(raw + q) != nv) continue;
                q += 2 + size_t(48) * nv;
                if (q + 2 > rn) continue;
            }
            const uint32_t ni = u16(raw + q);
            const size_t end = q + 2 + size_t(ni) * 2;
            if (end + 4 > rn || !((raw[end] == 0xff && raw[end + 1] == 0xff) || (!raw[end] && !raw[end + 1]))) continue;
            const uint32_t count = u16(raw + end + 2);
            if (count < 3 || end + 4 + size_t(count) * 2 > rn) continue;
            std::vector<uint32_t> strip(count);
            uint32_t lo = 0xffff, hi = 0;
            for (uint32_t k = 0; k < count; k++) {
                strip[k] = u16(raw + end + 4 + k * 2);
                lo = std::min(lo, strip[k]), hi = std::max(hi, strip[k]);
            }
            if (hi >= nv) continue;
            const uint8_t* vb = raw + p + 2 + size_t(lo) * 32;
            const uint32_t n = hi - lo + 1;
            for (auto& x : strip) x -= lo;
            // the key: FNV-1a over the layout, each index, and each vertex's first 16 bytes when first indexed
            uint64_t h = 14695981039346656037ull;
            auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
            for (uint64_t x : {63ull, 1ull, uint64_t(count), uint64_t(n), 6ull, 32ull, 0ull, 42ull + (12ull << 16), 32ull, 4ull})
                mix(x);
            for (uint64_t off : {16ull, 20ull, 24ull, 28ull}) mix(38 + (off << 16)), mix(32), mix(2);
            std::vector<uint8_t> seen(n, 0);
            for (uint32_t x : strip) {
                mix(x);
                if (!seen[x]) {
                    seen[x] = 1;
                    for (int w = 0; w < 4; w++) mix(u32(vb + size_t(x) * 32 + w * 4));
                }
            }
            auto found = index.find(h);
            if (found != index.end()) {
                gpu::GameModelData& m = out[found->second];
                if (m.model.find(base) == std::string::npos && m.model.size() < 200) m.model += " | " + base;
                continue;
            }
            // the diffuse texture: the first of the length-prefixed names running up to the stream (else this one)
            std::string mat = TextureStem(std::string(reinterpret_cast<const char*>(raw + s0), e + 4 - s0));
            std::string diffuse;
            size_t at = p;
            for (int guard = 0; guard < 8; guard++) {
                bool got = false;
                for (size_t len = 6; len <= 0x60 && len + 4 <= at; len++) {
                    const size_t ns = at - len;
                    if (u32(raw + ns - 4) != len || !TexExt(raw + at - 5)) continue;
                    bool chars = true;
                    for (size_t c = ns; c + 5 < at && chars; c++) chars = TexChar(raw[c]);
                    if (!chars) continue;
                    diffuse = std::string(reinterpret_cast<const char*>(raw + ns), len - 1);
                    at = ns - 4;
                    got = true;
                    break;
                }
                if (!got) break;
            }
            float scale = 0;
            std::memcpy(&scale, raw + p + 2 + size_t(nv) * 32, 4);
            gpu::GameModelData m;
            m.key = h, m.n = count, m.model = base;
            m.texture = diffuse.empty() ? mat : TextureStem(diffuse);
            if (auto t = tex_keys.find(m.texture); t != tex_keys.end()) m.tex_key = t->second;
            m.uv = !diffuse.empty() && scale > 0 && scale < 20;
            m.v.resize(size_t(n) * 8);
            for (uint32_t k = 0; k < n; k++) {
                const uint8_t* r = vb + size_t(k) * 32;
                float* o = &m.v[size_t(k) * 8];
                std::memcpy(o, r, 12);
                const uint32_t u = u32(r + 12);
                float nx = float(int32_t(u << 21) >> 21) / 1023.0f, ny = float(int32_t(u << 10) >> 21) / 1023.0f,
                      nz = float(int32_t(u) >> 22) / 511.0f;
                const float l = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (l > 1e-9f) nx /= l, ny /= l, nz /= l; else ny = 1;
                o[3] = nx, o[4] = ny, o[5] = nz;
                const int16_t s = int16_t(u16(r + 16)), t = int16_t(u16(r + 18));
                o[6] = m.uv ? float(s) * scale : 0.0f, o[7] = m.uv ? float(t) * scale : 0.0f;
            }
            for (uint32_t k = 0; k + 2 < count; k++) {
                uint32_t a = strip[k], b = strip[k + 1], c = strip[k + 2];
                if (k & 1) std::swap(a, c);
                if (a == b || b == c || a == c) continue;
                m.tri.insert(m.tri.end(), {a, b, c});
            }
            if (m.tri.empty()) continue;
            index[h] = out.size();
            out.push_back(std::move(m));
        }
        i += 8 + L - 1;  // (as the tools' search: on from the name, a model inside another found too)
    }
}

// keep false: names, sizes and keys only (the estimate), not the pixels
std::vector<GameTexture> FindTextures(std::string& error, bool keep = true, fs::path path = GamePath(),
                                      const std::unordered_set<uint64_t>* want = nullptr) {
    std::vector<GameTexture> out;
    std::set<uint64_t> seen;
    std::error_code ec;
    if (path.empty() || !fs::exists(path, ec)) {
        error = "The game was not found: choose your disc image or game folder first.";
        return out;
    }
    std::vector<uint8_t> data;
    if (fs::is_regular_file(path, ec)) {
        kernel::Disc disc;
        if (!disc.Open(path, error)) return out;
        const kernel::Disc::Entry* root = disc.Find("");
        for (const auto& e : root ? root->children : std::vector<kernel::Disc::Entry>{}) {
            if (e.dir || Lower(fs::path(e.name).extension().string()) != ".bin") continue;
            // a bundle that does not read stops the run: a pack missing its textures must not look finished
            if (!disc.Load(e.name, data) || data.size() != e.size) {
                error = "Could not read " + e.name + " from the disc image.";
                return {};
            }
            ParseBundle(data, out, seen, keep, nullptr, want);
            if (want && out.size() >= want->size()) break;  // all found
        }
    } else {
        fs::directory_iterator it(path, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            const fs::path& p = it->path();
            if (!it->is_regular_file() || Lower(p.extension().string()) != ".bin") continue;
            std::ifstream f(p, std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(f), {});
            std::error_code size_ec;
            if ((!f.good() && !f.eof()) || data.size() != fs::file_size(p, size_ec) || size_ec) {
                error = "Could not read " + p.filename().string() + " from the game folder.";
                return {};
            }
            ParseBundle(data, out, seen, keep, nullptr, want);
            if (want && out.size() >= want->size()) break;
        }
        if (ec) {
            error = "Could not list the game folder.";
            return {};
        }
    }
    if (out.empty()) error = "No textures were found in the game's level files.";
    return out;
}

// the sorted dump's folders (texture_dump_sorted): the in-game dump's, and unsorted for a texture the game was not
// seen drawing yet
constexpr const char* kSortFolders[] = {"world", "particles", "hud", "menus", "unsorted"};  // unsorted: older dumps

// a texture dumped before under name: in the dumps folder or any of the sorted ones; empty when none
fs::path DumpedBefore(const std::string& name) {
    std::error_code ec;
    fs::path top = TexOut() / name;
    if (fs::exists(top, ec)) return top;
    for (const char* f : kSortFolders)
        if (fs::path p = TexOut() / f / name; fs::exists(p, ec)) return p;
    return {};
}

// a disc texture's folder from its own name (the bundles keep the artists' file names), for those the game was not
// seen drawing: its effects (smoke, fire, sparks, flashes, tracers, splashes, decals, lights' glows), its HUD (hud_*,
// the maps' backgrounds among them), its menus (ui_*, menu_*, the loading and rating screens) and the rest: the
// world's planes, zeppelins, buildings, terrain, sky and water
const char* SortByName(std::string name) {
    name = Lower(name);
    auto starts = [&](std::initializer_list<const char*> heads) {
        for (const char* h : heads)
            if (name.rfind(h, 0) == 0) return true;
        return false;
    };
    if (starts({"hud_"})) return "hud";
    if (starts({"ui_", "menu_", "esrb_", "searching_wait", "gauntlet_bk"})) return "menus";
    if (starts({"15_frame", "aa_flak", "aaflak", "beacon_", "blast", "boatwake", "bolt!", "boost.", "bullet",
                "burst", "cloudpuff", "corona", "damage_small", "debris_", "decal_", "dirt_debris", "duststorm",
                "extrusion_", "feather", "fire_", "fireball", "firering", "flak", "flare", "headlight",
                "holedmg_glow", "lightcone", "lightning", "mask_far", "mask_near", "muzzle", "pa__faneffect",
                "pa_projectionlight", "pa_roomglow", "pa_yellowglow", "pa_greenglow", "pa_blueglow", "particle",
                "ripples", "rock1.", "rocketexhaust", "rocketflare", "shell_", "shockwave", "smoke", "spark",
                "splash", "strobe_", "tornado", "tracer", "waterdrop", "waterfall", "wep_debris"}))
        return "particles";
    return "world";
}

// the in-game dump's record of each texture's folder (texturedumper::kDumpRecord): by file name
std::map<std::string, std::string> SortRecord() {
    std::map<std::string, std::string> out;
    std::ifstream in(TexOut() / gpu::texturedumper::kDumpRecord);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t tab = line.find('\t');
        if (tab != std::string::npos) out.emplace(line.substr(0, tab), line.substr(tab + 1));
    }
    return out;
}

// every bundle texture as a PNG under the name the in-game dump and the texture pack use; one written before stays.
// Sorted: into the folder the in-game dump saw the game draw it as (particles, hud, menus, world), else unsorted
int DumpTextures() {
    namespace td = gpu::texturedumper;
    SayProgress(0, "Reading the game's textures");
    std::string error;
    std::vector<GameTexture> all = FindTextures(error);
    if (!error.empty()) {
        Say("%s", error.c_str());
        return 1;
    }
    std::error_code ec;
    fs::create_directories(TexOut(), ec);
    fs::create_directories(app::ExeDir() / "textures" / "replacement", ec);  // ready for the edited images
    std::ofstream manifest;
    if (std::wcsstr(GetCommandLineW(), L"--dump-local-textures")) {
        manifest.open(TexOut() / "current.txt", std::ios::trunc);
        for (const auto& t : all) manifest << td::NameOf(t.key, t.desc) << "\n";
        manifest.close();
        if (!manifest) return 1;
    }
    const bool sorted = app::Get().texture_dump_sorted;
    const std::map<std::string, std::string> record = sorted ? SortRecord() : std::map<std::string, std::string>{};
    if (sorted)
        for (const char* f : kSortFolders)
            if (std::string(f) != "unsorted") fs::create_directories(TexOut() / f, ec);
    size_t written = 0, failed = 0, by_name = 0, moved = 0;
    for (size_t i = 0; i < all.size(); i++) {
        const GameTexture& t = all[i];
        if (i % 16 == 0) SayProgress(double(i) / double(all.size()), "Writing texture %zu of %zu", i + 1, all.size());
        const std::string name = td::NameOf(t.key, t.desc);
        fs::path out = TexOut() / name;
        if (sorted) {
            // what the game was seen drawing it as, else what its name says
            auto it = record.find(name);
            bool known = it != record.end();
            by_name += !known;
            out = TexOut() / (known ? it->second : std::string(SortByName(t.name))) / name;
        }
        if (fs::path had = DumpedBefore(name); !had.empty()) {
            // written before into one folder or unsorted: moved to where it goes now
            if (had != out) {
                fs::rename(had, out, ec);
                moved += !ec;
            }
            continue;
        }
        std::vector<uint8_t> bgra;
        if (!td::DecodeBgra(t.desc, t.level0.data(), bgra) ||
            !td::WriteBgra(out, bgra, t.desc.width, t.desc.height)) {
            LOGW("game dump: %s (%ux%u) not written", t.name.c_str(), t.desc.width, t.desc.height);
            failed++;
            continue;
        }
        // the game's own name beside the key, for finding a texture by what it is
        std::ofstream(TexOut() / "names.txt", std::ios::app) << name << "\t" << t.name << "\n";
        written++;
    }
    LOGR("game dump: %zu textures written, %zu there before, %zu failed%s", written, all.size() - written - failed,
         failed, sorted ? "; sorted by the in-game dump's record" : "");
    if (sorted)
        LOGR("game dump: sorted %zu textures by what the game was seen drawing them as, %zu by their names; %zu "
             "written before moved into their folders", all.size() - by_name, by_name, moved);
    if (sorted) fs::remove(TexOut() / "unsorted", ec);  // only once empty
    if (failed) {
        Say("%zu of %zu textures could not be written (see the log).", failed, all.size());
        return 1;
    }
    SayProgress(1, "All %zu textures are in textures\\%s", all.size(), TexOut().filename().string().c_str());
    return 0;
}

// a video's share of the conversion's time: its size in bytes
uint64_t Weight(const Movie& m) {
    std::error_code ec;
    uint64_t n = m.entry ? m.entry->size : m.file.empty() ? 0 : uint64_t(fs::file_size(m.file, ec));
    return std::max<uint64_t>(n, 1);
}

// a lossless MP4's size, estimated: x264's fastest lossless preset keeps about 7.5 bits a pixel of these cutscenes
// (more than half of raw YUV 4:2:0's 12), ALAC about 110 KB a second of the stereo sound
double Seconds(const Movie& m) { return m.fps_num ? double(m.frames) * m.fps_den / m.fps_num : 0; }
uint64_t Mp4Bytes(const Movie& m) {
    return uint64_t(double(m.width) * m.height * m.frames * 7.5 / 8 + Seconds(m) * 110e3) + 64 * 1024;
}

// every video as the game has it: its Bink file (.bik) copied as it is, no conversion; one written before stays
int DumpMoviesRaw() {
    SayProgress(0, "Looking for the game's movies");
    Game g = FindMovies();
    if (!g.error.empty()) {
        Say("%s", g.error.c_str());
        return 1;
    }
    std::error_code ec;
    std::vector<const Movie*> todo;
    uint64_t total = 0;
    for (const Movie& m : g.movies)
        if (!fs::exists(MovieOut() / (m.name + m.ext), ec)) todo.push_back(&m), total += Weight(m);
    if (todo.empty()) {
        SayProgress(1, "All %zu videos are in movies\\dumps", g.movies.size());
        return 0;
    }
    fs::space_info sp = fs::space(app::ExeDir(), ec);
    if (!ec && sp.available < total + (64ull << 20)) {
        Say("Dumping the videos needs %.1f GB of free disk space beside the game (%.1f GB free).",
            double(total) / (1 << 30), double(sp.available) / (1 << 30));
        return 1;
    }
    fs::create_directories(MovieOut(), ec);
    fs::create_directories(app::ExeDir() / "movies" / "replacement", ec);
    uint64_t done = 0;
    for (size_t i = 0; i < todo.size(); i++) {
        const Movie& m = *todo[i];
        SayProgress(double(done) / double(total), "Copying video %zu of %zu: %s", i + 1, todo.size(), m.name.c_str());
        const fs::path out = MovieOut() / (m.name + m.ext), part = MovieOut() / (m.name + m.ext + ".part");
        bool ok = false;
        if (!m.entry) {  // a game folder: the file itself
            fs::copy_file(m.file, part, fs::copy_options::overwrite_existing, ec);
            ok = !ec;
        } else {  // a disc image: read out of it
            std::ofstream f(part, std::ios::binary | std::ios::trunc);
            std::vector<char> buf(1 << 20);
            for (uint64_t pos = 0; pos < m.entry->size;) {
                uint32_t n = g.disc->Read(*m.entry, pos, buf.data(), uint32_t(buf.size()));
                if (!n) break;
                f.write(buf.data(), n);
                pos += n;
            }
            ok = bool(f) && f.tellp() == std::streamoff(m.entry->size);
        }
        if (ok) {
            fs::rename(part, out, ec);  // whole or not at all: a stopped run leaves no half file under the name
            ok = !ec;
        }
        if (!ok) {
            fs::remove(part, ec);
            Say("Could not copy %s%s from the game; the videos copied so far are kept, and the next run carries on.",
                m.name.c_str(), m.ext.c_str());
            return 1;
        }
        done += Weight(m);
    }
    LOGR("game dump: %zu videos copied as they are (Bink) into %s", todo.size(), MovieOut().string().c_str());
    SayProgress(1, "All %zu videos are in movies\\dumps", g.movies.size());
    return 0;
}

// every video as an MP4 with nothing lost: each frame exactly as Bink decodes it (H.264 lossless, x264's fastest
// preset) and its sound as ALAC; one written before stays. FFmpeg (downloaded once) does the conversion. Lossless
// H.264 is a profile Windows' own decoder does not play: for editing and upscaling, not as a replacement as it is
int DumpMoviesMp4() {
    SayProgress(0, "Looking for the game's movies");
    Game g = FindMovies();
    if (!g.error.empty()) {
        Say("%s", g.error.c_str());
        return 1;
    }
    std::error_code ec;
    std::vector<const Movie*> todo;
    uint64_t total = 0;
    for (const Movie& m : g.movies)
        if (!fs::exists(MovieOut() / (m.name + ".mp4"), ec)) todo.push_back(&m), total += Weight(m);
    if (todo.empty()) {
        SayProgress(1, "All %zu videos are in movies\\dumps", g.movies.size());
        return 0;
    }
    uint64_t need = 256ull << 20;  // what is left to write, estimated, and room to spare
    for (const Movie* m : todo) need += Mp4Bytes(*m) + Mp4Bytes(*m) / 4;
    fs::space_info sp = fs::space(app::ExeDir(), ec);
    if (!ec && sp.available < need) {
        Say("Dumping the videos as lossless MP4 needs about %.1f GB of free disk space beside the game (%.1f GB free).",
            double(need) / (1 << 30), double(sp.available) / (1 << 30));
        return 1;
    }
    fs::path ffmpeg = GetTool(kFfmpeg, 0.0, 0.05);
    if (ffmpeg.empty()) return 1;
    fs::create_directories(MovieOut(), ec);
    fs::create_directories(app::ExeDir() / "movies" / "replacement", ec);
    uint64_t done = 0;
    for (size_t i = 0; i < todo.size(); i++) {
        const Movie& m = *todo[i];
        SayProgress(0.05 + 0.95 * double(done) / double(total), "Writing video %zu of %zu: %s", i + 1, todo.size(),
                    m.name.c_str());
        fs::remove_all(Work(), ec);
        fs::create_directories(Work(), ec);
        fs::path bik, part = Work() / "out.mp4";
        bool ok = BinkFile(g, m, bik);
        if (!ok) Say("Could not read %s%s from the game.", m.name.c_str(), m.ext.c_str());
        // every frame once at the movie's own size and rate, every audio track it has
        if (ok)
            ok = RunTool(ffmpeg,
                         L"-v error -y -i " + Q(bik) +
                             L" -map 0:v:0 -map 0:a? -fps_mode passthrough -c:v libx264 -preset ultrafast -qp 0 "
                             L"-pix_fmt yuv420p -c:a alac -movflags +faststart " +
                             Q(part),
                         Work());
        if (ok) {
            fs::rename(part, MovieOut() / (m.name + ".mp4"), ec);
            ok = !ec;
        }
        fs::remove_all(Work(), ec);
        if (!ok) {
            Say("FFmpeg could not convert %s%s; the videos written so far are kept, and the next run carries on.",
                m.name.c_str(), m.ext.c_str());
            return 1;
        }
        done += Weight(m);
    }
    LOGR("game dump: %zu videos written as lossless MP4 into %s", todo.size(), MovieOut().string().c_str());
    SayProgress(1, "All %zu videos are in movies\\dumps", g.movies.size());
    return 0;
}

// the videos as the dump_video_format setting asks
int DumpMovies() { return app::Get().dump_video_format == 1 ? DumpMoviesMp4() : DumpMoviesRaw(); }

}  // namespace

void InstallTextureReader() {
    gpu::g_bundle_layouts = [](const std::vector<uint8_t>& bytes) {
        std::vector<gpu::TextureDesc> layouts;
        std::vector<GameTexture> unused;
        std::set<uint64_t> seen;
        ParseBundle(bytes, unused, seen, false, &layouts);
        return layouts;
    };
    // every model section of the game, for the model viewer with no level loaded (and its textures' keys by name)
    gpu::g_game_models = [](std::vector<gpu::GameModelData>& out) {
        std::string error;
        std::map<std::string, uint64_t> tex_keys;
        std::map<uint64_t, size_t> index;
        std::vector<GameTexture> names;
        std::set<uint64_t> seen;
        const bool ok = ForEachBundle(error, [&](const std::string&, const std::vector<uint8_t>& data) {
            names.clear();
            ParseBundle(data, names, seen, false);
            for (const GameTexture& t : names) tex_keys.emplace(TextureStem(t.name), t.key);
            ParseModels(data, index, out, tex_keys);
        });
        // a texture named before its bundle came: looked up again now every name is known
        for (auto& m : out)
            if (!m.tex_key)
                if (auto t = tex_keys.find(m.texture); t != tex_keys.end()) m.tex_key = t->second;
        if (!ok) LOGW("model viewer: %s", error.c_str());
        LOGR("model viewer: %zu model sections read from the game's files", out.size());
        return ok;
    };
    // the viewers' vanilla textures with no level loaded: those asked for, from the game's own files
    gpu::g_game_textures = [](const std::vector<uint64_t>& want, std::vector<gpu::GameTextureData>& out) {
        const std::unordered_set<uint64_t> w(want.begin(), want.end());
        std::string error;
        std::vector<GameTexture> found = FindTextures(error, true, GamePath(), &w);
        for (auto& t : found) out.push_back({t.key, t.desc, std::move(t.level0)});
        if (!error.empty()) LOGW("viewer textures: %s", error.c_str());
        return !found.empty() || error.empty();
    };
}

bool Wanted() {
    const wchar_t* cmd = GetCommandLineW();
    return std::wcsstr(cmd, L"--dump-game") || std::wcsstr(cmd, L"--prepare") ||
           std::wcsstr(cmd, L"--dump-local-textures") || std::wcsstr(cmd, L"--dump-local-videos");
}

bool Done() {
    std::ifstream f(DoneFile());
    std::string line;
    return std::getline(f, line) && line == kDoneLine;
}

int Run() {
    // the log also writes to stderr: the step's output is only its own lines (the log file keeps them all)
    std::freopen("NUL", "w", stderr);
    const wchar_t* cmd = GetCommandLineW();
    if (std::wcsstr(cmd, L"--dump-local-textures")) {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        app::Get().texture_dump_sorted = false;
        int result = DumpTextures();
        if (SUCCEEDED(co)) CoUninitialize();
        return result;
    }
    if (std::wcsstr(cmd, L"--dump-local-videos")) return DumpMoviesMp4();  // FFmpeg fetched once, then each cutscene
    if (!std::wcsstr(cmd, L"--dump-game")) {
        SayProgress(1, "Nothing to prepare");
        return 0;
    }
    constexpr double dump_base = 0, dump_span = 1;
    std::error_code ec;
    if (std::wcsstr(GetCommandLineW(), L"--prepare")) {
        // RecompLauncher runs its setup step again after every new release: a finished dump stays as it is
        if (Done()) {
            SayProgress(1, "Already built");
            return 0;
        }
        // and it ends the whole step when stopped: a work folder an earlier run left is cleared first
        for (const auto& e : fs::directory_iterator(app::ExeDir() / "movies", ec))
            if (e.is_directory() && e.path().filename().string().rfind("dump-work-", 0) == 0 && e.path() != Work())
                fs::remove_all(e.path(), ec);
        ec.clear();
    }
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // WIC, for the PNG files
    fs::remove(DoneFile(), ec);
    // the textures take a minute or two, the videos most of the time: the bar is split by that
    g_base = dump_base, g_span = dump_span * 0.15;
    int rc = DumpTextures();
    if (rc == 0) {
        g_base = dump_base + dump_span * 0.15, g_span = dump_span * 0.85;
        rc = DumpMovies();
    }
    if (rc == 0) {
        std::ofstream(DoneFile()) << kDoneLine << "\n";
        Say("Done: textures in textures\\dumps, videos in movies\\dumps.");
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return rc;
}

namespace {

std::mutex g_mu;
HANDLE g_child = nullptr;
std::atomic<bool> g_running{false}, g_failed{false};
std::atomic<double> g_progress{0};
std::string g_message;

void SetMessage(const std::string& m) {
    std::lock_guard<std::mutex> lock(g_mu);
    g_message = m;
}

// the child's lines: "progress <f> <text>" moves the bar, any other line is a message to show
void ReadLines(HANDLE pipe) {
    std::string pending;
    char buf[512];
    DWORD n;
    while (ReadFile(pipe, buf, sizeof buf, &n, nullptr) && n) {
        pending.append(buf, n);
        for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            double f;
            int used = 0;
            if (std::sscanf(line.c_str(), "progress %lf %n", &f, &used) == 1 && used > 0) {
                g_progress = f;
                SetMessage(line.substr(size_t(used)));
            } else if (!line.empty()) {
                SetMessage(line);
            }
        }
    }
}

}  // namespace

void Start() {
    if (g_running) return;
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
std::wstring cmd = L"\"" + std::wstring(self) + L"\" --dump-game --no-launcher";
    if (!app::Get().game_path.empty()) cmd += L" \"--game=" + Wide(app::Get().game_path) + L"\"";
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &sa, 0)) return;
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write;
    si.hStdError = write;  // the step sends its log elsewhere: anything here is a crash message worth showing
    PROCESS_INFORMATION pi{};
    bool ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                             app::ExeDir().wstring().c_str(), &si, &pi);
    CloseHandle(write);
    if (!ok) {
        CloseHandle(read);
        g_failed = true;
        SetMessage("Could not start the dump.");
        return;
    }
    CloseHandle(pi.hThread);
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_child = pi.hProcess;
    }
    g_progress = 0;
    g_failed = false;
    g_running = true;
    SetMessage("Starting");
    std::thread([read, proc = pi.hProcess] {
        ReadLines(read);
        CloseHandle(read);
        WaitForSingleObject(proc, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(proc, &code);
        {
            std::lock_guard<std::mutex> lock(g_mu);
            CloseHandle(proc);
            g_child = nullptr;
        }
        g_failed = code != 0;
        g_running = false;
    }).detach();
}

void Stop() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_child) TerminateProcess(g_child, 1);  // its tools go with it (job object)
}

bool Running() { return g_running; }
double Progress() { return g_progress; }
bool Failed() { return g_failed; }

std::string Message() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_message;
}

namespace {

std::mutex g_est_mu;
Sizes g_est;
std::string g_est_key;  // the game and format the measurement is for
std::atomic<bool> g_est_busy{false};
bool g_est_was_running = false;

uint64_t FolderBytes(const fs::path& dir, size_t* files = nullptr) {
    uint64_t n = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, ec), end;
    for (; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec)) n += it->file_size(ec), files ? ++*files : 0;
    return n;
}

// path: the game, read on the launcher's thread (the settings are not for other threads)
Sizes Measure(const fs::path& path, uint32_t format, const fs::path& exe_dir) {
    namespace td = gpu::texturedumper;
    Sizes z;
    std::error_code ec;
    std::vector<GameTexture> tex = FindTextures(z.error, false, path);
    // a PNG of a game texture is about 45% of its plain 32-bit pixels (measured on a full dump); those written
    // count as they are
    for (const GameTexture& t : tex) {
        fs::path out = DumpedBefore(td::NameOf(t.key, t.desc));
        uint64_t have = out.empty() ? 0 : uint64_t(fs::file_size(out, ec));
        if (have) z.textures_written++;
        z.textures_bytes += have ? have : uint64_t(t.desc.width) * t.desc.height * 4 * 45 / 100 + 128;
    }
    z.textures = tex.size();
    Game g = FindMovies(path);
    if (z.error.empty()) z.error = g.error;
    for (const Movie& m : g.movies) {
        z.videos_raw += Weight(m);
        z.videos_mp4 += Mp4Bytes(m);
        z.video_seconds += Seconds(m);
        if (fs::exists(MovieOut() / (m.name + (format == 1 ? std::string(".mp4") : m.ext)), ec)) z.videos_written++;
    }
    z.videos = g.movies.size();
    z.written_bytes = FolderBytes(TexOut()) + FolderBytes(MovieOut());
    fs::space_info sp = fs::space(exe_dir, ec);
    if (!ec) z.free_bytes = sp.available;
    z.ready = true;
    return z;
}

}  // namespace

Sizes Estimate() {
    uint32_t format = app::Get().dump_video_format;
    fs::path path = GamePath();
    std::string key = path.string() + "|" + std::to_string(format);
    bool running = g_running;
    std::lock_guard<std::mutex> lock(g_est_mu);
    bool finished = g_est_was_running && !running;  // a dump wrote files: measure what is there now
    g_est_was_running = running;
    if ((key != g_est_key || finished) && !g_est_busy) {
        g_est_key = key;
        g_est_busy = true;
        std::thread([path, format, dir = app::ExeDir()] {
            Sizes z = Measure(path, format, dir);
            std::lock_guard<std::mutex> l(g_est_mu);
            g_est = z;
            g_est_busy = false;
        }).detach();
    }
    return g_est;
}

}  // namespace game_dump
