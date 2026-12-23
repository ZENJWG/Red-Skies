#include "steam_shortcut.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

#include "core/log.h"

#pragma comment(lib, "advapi32.lib")

namespace steam_shortcut {
namespace {

namespace fs = std::filesystem;
constexpr const char* kAppName = "Red Skies";

std::string g_detail;

std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

bool RegString(const wchar_t* key, const wchar_t* name, std::wstring& out) {
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS || !bytes)
        return false;
    std::wstring v(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, v.data(), &bytes) != ERROR_SUCCESS)
        return false;
    v.resize(wcsnlen(v.c_str(), v.size()));
    out = v;
    return true;
}

DWORD RegDword(const wchar_t* key, const wchar_t* name) {
    DWORD v = 0, bytes = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &v, &bytes) != ERROR_SUCCESS) return 0;
    return v;
}

// Steam writes its process id here while it runs (and leaves a stale one behind after a crash: checked)
bool SteamRunning() {
    DWORD pid = RegDword(L"Software\\Valve\\Steam\\ActiveProcess", L"pid");
    if (!pid) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    bool alive = false;
    DWORD code = 0;
    if (GetExitCodeProcess(h, &code) && code == STILL_ACTIVE) {
        wchar_t path[MAX_PATH];
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, path, &n)) {
            std::wstring name = fs::path(std::wstring(path, n)).filename().wstring();
            std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
            alive = name == L"steam.exe";
        }
    }
    CloseHandle(h);
    return alive;
}

// every Steam account's shortcuts file (the file need not exist yet: its config folder does)
std::vector<fs::path> ShortcutFiles(const fs::path& steam) {
    std::vector<fs::path> out;
    std::error_code ec;
    fs::path users = steam / L"userdata";
    for (fs::directory_iterator it(users, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        std::wstring id = it->path().filename().wstring();
        if (id.empty() || id == L"0" || !std::all_of(id.begin(), id.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
            continue;
        fs::path cfg = it->path() / L"config";
        if (fs::is_directory(cfg, ec)) out.push_back(cfg / L"shortcuts.vdf");
    }
    return out;
}

// ---- Steam's binary key-value format: a node is a type byte, a key (UTF-8, 0 ended), then its value; a map's
// children end with 0x08
struct Node {
    uint8_t type = 0;
    std::string key;
    std::string str;            // 0x01
    std::vector<uint8_t> raw;   // the fixed size values: 0x02 int32, 0x03 float, 0x04 pointer, 0x06 colour, 0x07
                                // uint64, 0x0A int64
    std::vector<Node> kids;     // 0x00
};

size_t FixedSize(uint8_t t) {
    switch (t) {
        case 0x02: case 0x03: case 0x04: case 0x06: return 4;
        case 0x07: case 0x0A: return 8;
        default: return 0;
    }
}

bool ReadCString(const std::vector<uint8_t>& b, size_t& at, std::string& out) {
    auto end = std::find(b.begin() + std::ptrdiff_t(at), b.end(), uint8_t(0));
    if (end == b.end()) return false;
    out.assign(b.begin() + std::ptrdiff_t(at), end);
    at = size_t(end - b.begin()) + 1;
    return true;
}

// the children of a map, up to and past its 0x08
bool ReadMap(const std::vector<uint8_t>& b, size_t& at, std::vector<Node>& kids, int depth) {
    if (depth > 32) return false;
    while (at < b.size()) {
        uint8_t t = b[at++];
        if (t == 0x08) return true;
        Node n;
        n.type = t;
        if (!ReadCString(b, at, n.key)) return false;
        if (t == 0x00) {
            if (!ReadMap(b, at, n.kids, depth + 1)) return false;
        } else if (t == 0x01) {
            if (!ReadCString(b, at, n.str)) return false;
        } else if (size_t sz = FixedSize(t)) {
            if (at + sz > b.size()) return false;
            n.raw.assign(b.begin() + std::ptrdiff_t(at), b.begin() + std::ptrdiff_t(at + sz));
            at += sz;
        } else {
            return false;  // a type this does not know: the file is left alone
        }
        kids.push_back(std::move(n));
    }
    return false;
}

void WriteMap(const std::vector<Node>& kids, std::vector<uint8_t>& out) {
    for (const Node& n : kids) {
        out.push_back(n.type);
        out.insert(out.end(), n.key.begin(), n.key.end());
        out.push_back(0);
        if (n.type == 0x00) {
            WriteMap(n.kids, out);
        } else if (n.type == 0x01) {
            out.insert(out.end(), n.str.begin(), n.str.end());
            out.push_back(0);
        } else {
            out.insert(out.end(), n.raw.begin(), n.raw.end());
        }
    }
    out.push_back(0x08);
}

Node Str(const char* key, const std::string& v) {
    Node n;
    n.type = 0x01;
    n.key = key;
    n.str = v;
    return n;
}
Node Int(const char* key, uint32_t v) {
    Node n;
    n.type = 0x02;
    n.key = key;
    n.raw.resize(4);
    std::memcpy(n.raw.data(), &v, 4);
    return n;
}
Node Map(const char* key) {
    Node n;
    n.type = 0x00;
    n.key = key;
    return n;
}

uint32_t Crc32(const std::string& s) {
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char ch : s) {
        c ^= ch;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

std::string Unquote(std::string s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
    return s;
}

fs::path Utf8Path(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

bool SamePath(const std::string& a, const std::string& b) {
    std::error_code ec;
    fs::path pa = fs::weakly_canonical(Utf8Path(Unquote(a)), ec);
    if (ec) pa = Utf8Path(Unquote(a));
    fs::path pb = fs::weakly_canonical(Utf8Path(Unquote(b)), ec);
    if (ec) pb = Utf8Path(Unquote(b));
    std::wstring wa = pa.wstring(), wb = pb.wstring();
    auto low = [](std::wstring& w) {
        std::transform(w.begin(), w.end(), w.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
    };
    low(wa);
    low(wb);
    return wa == wb;
}

fs::path ThisExe() {
    std::wstring p(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, p.data(), DWORD(p.size()));
        if (n < p.size()) {
            p.resize(n);
            break;
        }
        p.resize(p.size() * 2);
    }
    return fs::path(p);
}

bool ReadFile(const fs::path& p, std::vector<uint8_t>& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

// the file's root: its children, a "shortcuts" map among them (made when the file is new or empty)
bool Load(const fs::path& file, std::vector<Node>& root) {
    root.clear();
    std::error_code ec;
    if (!fs::exists(file, ec) || fs::file_size(file, ec) == 0) {
        root.push_back(Map("shortcuts"));
        return true;
    }
    std::vector<uint8_t> b;
    if (!ReadFile(file, b)) return false;
    size_t at = 0;
    if (!ReadMap(b, at, root, 0)) return false;
    if (std::none_of(root.begin(), root.end(), [](const Node& n) { return n.type == 0 && n.key == "shortcuts"; }))
        root.push_back(Map("shortcuts"));
    return true;
}

Node* Shortcuts(std::vector<Node>& root) {
    for (Node& n : root)
        if (n.type == 0 && n.key == "shortcuts") return &n;
    return nullptr;
}

bool HasExe(const Node& shortcuts, const std::string& exe) {
    for (const Node& e : shortcuts.kids) {
        if (e.type != 0) continue;
        for (const Node& f : e.kids) {
            std::string k = f.key;
            std::transform(k.begin(), k.end(), k.begin(), [](char c) { return char(std::tolower(uint8_t(c))); });
            if (f.type == 0x01 && k == "exe" && SamePath(f.str, exe)) return true;
        }
    }
    return false;
}

State Look(bool add) {
    std::wstring steam_w;
    if (!RegString(L"Software\\Valve\\Steam", L"SteamPath", steam_w)) {
        g_detail = "Steam is not installed.";
        return State::NoSteam;
    }
    fs::path steam(steam_w);
    std::vector<fs::path> files = ShortcutFiles(steam);
    if (files.empty()) {
        g_detail = "Steam has no account on this PC yet: sign in to Steam once, then try again.";
        return State::NoSteam;
    }
    const fs::path exe_path = ThisExe();
    const std::string exe = Utf8(exe_path.wstring());
    bool all_have = true;
    for (const fs::path& f : files) {
        std::vector<Node> root;
        if (!Load(f, root)) {
            g_detail = "Could not read " + Utf8(f.wstring()) + " (left as it is).";
            return State::Failed;
        }
        all_have = all_have && HasExe(*Shortcuts(root), exe);
    }
    if (all_have) {
        g_detail = "Red Skies is in your Steam library (non-Steam games). Launch it from Steam to start the launcher.";
        return State::Present;
    }
    if (SteamRunning()) {
        g_detail = "Close Steam first (Steam, Exit): it rewrites its shortcuts while it runs. Then press again.";
        return State::SteamRunning;
    }
    if (!add) {
        g_detail = "Adds Red Skies to your Steam library as a non-Steam game, with its icon, so you can start it "
                   "from Steam (and the Steam Deck's game mode, the overlay and controller settings work). Close "
                   "Steam first.";
        return State::Missing;
    }
    const std::string quoted_exe = "\"" + exe + "\"";
    const std::string dir = "\"" + Utf8(exe_path.parent_path().wstring()) + "\"";
    int added = 0;
    for (const fs::path& f : files) {
        std::vector<Node> root;
        if (!Load(f, root)) {
            g_detail = "Could not read " + Utf8(f.wstring()) + " (left as it is).";
            return State::Failed;
        }
        Node& sc = *Shortcuts(root);
        if (HasExe(sc, exe)) continue;
        int next = 0;
        for (const Node& e : sc.kids) next = std::max(next, std::atoi(e.key.c_str()) + 1);
        Node e = Map(std::to_string(next).c_str());
        e.kids.push_back(Int("appid", Crc32(quoted_exe + kAppName) | 0x80000000u));
        e.kids.push_back(Str("AppName", kAppName));
        e.kids.push_back(Str("Exe", quoted_exe));
        e.kids.push_back(Str("StartDir", dir));
        e.kids.push_back(Str("icon", exe));
        e.kids.push_back(Str("ShortcutPath", ""));
        e.kids.push_back(Str("LaunchOptions", ""));
        e.kids.push_back(Int("IsHidden", 0));
        e.kids.push_back(Int("AllowDesktopConfig", 1));
        e.kids.push_back(Int("AllowOverlay", 1));
        e.kids.push_back(Int("OpenVR", 0));
        e.kids.push_back(Int("Devkit", 0));
        e.kids.push_back(Str("DevkitGameID", ""));
        e.kids.push_back(Int("DevkitOverrideAppID", 0));
        e.kids.push_back(Int("LastPlayTime", 0));
        e.kids.push_back(Str("FlatpakAppID", ""));
        e.kids.push_back(Map("tags"));
        sc.kids.push_back(std::move(e));
        std::vector<uint8_t> out;
        WriteMap(root, out);
        // a backup of the old file, then the new one written beside it and moved over it
        std::error_code ec;
        if (fs::exists(f, ec)) fs::copy_file(f, fs::path(f).concat(L".redskies-backup"), fs::copy_options::overwrite_existing, ec);
        fs::path tmp = fs::path(f).concat(L".redskies-tmp");
        {
            std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
            o.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
            if (!o) {
                g_detail = "Could not write " + Utf8(tmp.wstring()) + ".";
                return State::Failed;
            }
        }
        if (!MoveFileExW(tmp.c_str(), f.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            fs::remove(tmp, ec);
            g_detail = "Could not replace " + Utf8(f.wstring()) + ".";
            return State::Failed;
        }
        added++;
        LOGR("steam: added Red Skies as a non-Steam game in %s", Utf8(f.wstring()).c_str());
    }
    g_detail = "Added to Steam" + std::string(added > 1 ? " (every account on this PC)" : "") +
               ". Start Steam: Red Skies is in your library under non-Steam games.";
    return State::Present;
}

}  // namespace

State Check() { return Look(false); }
State Add() { return Look(true); }
const std::string& Detail() { return g_detail; }

}  // namespace steam_shortcut
