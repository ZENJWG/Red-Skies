#include "asset_packs.h"
#include "download.h"
#include "app/app.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <thread>
#include <vector>
#include <unordered_set>

namespace fs = std::filesystem;
namespace asset_packs {
namespace {
std::mutex lock;
State state;
std::atomic<bool> cancelled{false};
std::thread worker;
bool pending_enable = false;
const char* Id(Pack p) { return p == Pack::Meshes ? "1X1_m_gFlclwi-FTThhgcoydqnrSYLuSp" : "1qUoh5kB0__B4w8zE8b-AdBAzVJjFKAp0"; }
const wchar_t* Folder(Pack p) { return p == Pack::Meshes ? L"meshes" : L"textures"; }
void Set(Phase phase, std::string text) {
    std::lock_guard guard(lock);
    state.phase = phase;
    state.message = std::move(text);
}
void Require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
std::wstring Lower(std::wstring s) { for (auto& c : s) c = wchar_t(std::towlower(c)); return s; }
std::wstring Quote(const fs::path& p) { return L"\"" + p.wstring() + L"\""; }
// Refuse symlinks, junctions and other reparse points in all trees that will be read or modified.
void Plain(const fs::path& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        Require(e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND, "Cannot inspect pack path.");
        return;
    }
    Require(!(a & FILE_ATTRIBUTE_REPARSE_POINT), "Pack path contains a link or junction.");
}
void PlainTree(const fs::path& root) {
    Plain(root);
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        Plain(e.path());
        Require(e.is_directory() || e.is_regular_file(), "Unsupported archive entry type.");
    }
}
// Use the system bsdtar, not an executable from the downloaded archive or current directory.
bool Tar(const std::wstring& args, const fs::path& output) {
    wchar_t sys[MAX_PATH]{};
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    fs::path exe = fs::path(sys) / L"tar.exe";
    std::wstring cmd = Quote(exe) + L" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE file = CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (input == INVALID_HANDLE_VALUE) { CloseHandle(file); return false; }
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = input; si.hStdOutput = file; si.hStdError = file;
    PROCESS_INFORMATION pi{};
    BOOL started = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(input); CloseHandle(file);
    if (!started) return false;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code == 0;
}
bool Magic(const fs::path& archive) {
    unsigned char b[8]{};
    std::ifstream f(archive, std::ios::binary);
    f.read(reinterpret_cast<char*>(b), sizeof b);
    return (b[0]=='P' && b[1]=='K' && ((b[2]==3 && b[3]==4) || (b[2]==5 && b[3]==6))) ||
           (b[0]==0x37 && b[1]==0x7a && b[2]==0xbc && b[3]==0xaf && b[4]==0x27 && b[5]==0x1c) ||
           (b[0]=='R' && b[1]=='a' && b[2]=='r' && b[3]=='!' && b[4]==0x1a && b[5]==7);
}
// Reject traversal, drive letters, alternate streams, device names and ambiguous Windows names.
void CheckName(std::string name) {
    if (!name.empty() && name.back() == '\r') name.pop_back();
    Require(!name.empty() && name.front() != '/', "Archive contains an absolute or empty path.");
    Require(name.find_first_of("\\\\:<>\"|?*") == name.npos, "Archive contains an unsafe Windows path.");
    size_t start = 0;
    while (start < name.size()) {
        size_t end = name.find('/', start);
        std::string part = name.substr(start, end == name.npos ? name.npos : end - start);
        if (part == ".") { if (end == name.npos) break; start = end + 1; continue; }
        Require(!part.empty() && part != ".." && part.back() != '.' && part.back() != ' ', "Archive contains an unsafe path component.");
        for (unsigned char c : part) Require(c >= 32 && c != 127, "Archive contains a control character.");
        auto device = part.substr(0, part.find('.'));
        for (auto& c : device) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        static const std::regex device_regex("CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9]");
        Require(!std::regex_match(device, device_regex), "Archive contains a Windows device name.");
        if (end == name.npos) break;
        start = end + 1;
    }
}
void CheckArchive(const fs::path& archive, const fs::path& stage) {
    auto listing = stage / L"names.txt", types = stage / L"types.txt";
    Require(Tar(L"-tf " + Quote(archive), listing), "Cannot list archive. Windows tar.exe must support this archive format.");
    Require(Tar(L"-tvf " + Quote(archive), types), "Cannot inspect archive entry types.");
    size_t count = 0, count_types = 0;
    std::string line;
    std::ifstream names(listing), verbose(types);
    while (std::getline(names, line)) { CheckName(line); Require(++count <= 1000000, "Too many archive entries."); }
    while (std::getline(verbose, line)) {
        Require(!line.empty() && (line.front() == '-' || line.front() == 'd') && line.find(" link to ") == line.npos && line.find(" -> ") == line.npos,
                "Archive includes a link or non-regular file.");
        ++count_types;
    }
    Require(names.eof() && verbose.eof() && count && count == count_types, "Cannot validate archive listing.");
}
// Match the renderer's actual lookup keys, including the separate PBR key namespace.
std::wstring AssetKey(Pack p, const fs::path& file) {
    const auto name = Lower(file.filename().wstring());
    static const std::wregex mesh(L"[1-9][0-9]*_([0-9a-f]{16})\\.(obj|rsm)");
    if (p == Pack::Meshes) {
        if (name == L"modeldetails.rsp" || name == L"nativelodaliases.rla") return name;
        std::wsmatch m;
        return std::regex_match(name, m, mesh) ? m[1].str() : std::wstring();
    }
    auto ext = Lower(file.extension().wstring());
    if (ext != L".png" && ext != L".dds") return {};
    auto stem = Lower(file.stem().wstring());
    if (stem.ends_with(L"_ps") || stem.ends_with(L"_hs") || stem.ends_with(L"_src")) return {};
    for (size_t pos = 0; pos < stem.size();) {
        auto end = stem.find(L'_', pos);
        auto token = stem.substr(pos, end == stem.npos ? stem.npos : end - pos);
        if (token.size() == 16 && token != L"0000000000000000" && token.find_first_not_of(L"0123456789abcdef") == token.npos)
            return token + (stem.ends_with(L"_rs") ? L"_rs" : L"");
        if (end == stem.npos) break;
        pos = end + 1;
    }
    return {};
}
bool ValidAsset(Pack p, const fs::path& file) { return !AssetKey(p, file).empty(); }
bool IsScratch(const fs::path& rel) {
    for (auto& part : rel) {
        auto s = Lower(part.wstring());
        if (s == L"dumps" || s == L"_maps" || s == L"__macosx" || s == L".git") return true;
    }
    return false;
}
// Prefer a named replacement directory, then a meshes/textures wrapper, then a flat or wrapped pack.
fs::path PayloadRoot(const fs::path& extracted, Pack p) {
    std::vector<fs::path> explicit_roots, replacement_roots, kind_roots;
    for (const auto& e : fs::recursive_directory_iterator(extracted)) {
        if (!e.is_directory() || IsScratch(e.path().lexically_relative(extracted))) continue;
        auto name = Lower(e.path().filename().wstring());
        auto parent = Lower(e.path().parent_path().filename().wstring());
        if (name == L"replacement") {
            if (parent == Folder(p)) explicit_roots.push_back(e.path());
            else if (parent != L"meshes" && parent != L"textures" && parent != L"movies") replacement_roots.push_back(e.path());
        }
        if (name == Folder(p)) kind_roots.push_back(e.path());
    }
    for (auto* group : {&explicit_roots, &replacement_roots, &kind_roots}) {
        if (group->empty()) continue;
        Require(group->size() == 1, "Archive has multiple possible pack roots; use an archive with one replacement folder.");
        return group->front();
    }
    fs::path root = extracted;
    // Strip only a single common wrapper chain, not named metadata folders.
    for (;;) {
        fs::path only;
        bool multiple = false;
        for (const auto& e : fs::directory_iterator(root)) {
            if (IsScratch(e.path().lexically_relative(root))) continue;
            if (e.is_regular_file() && !ValidAsset(p, e.path())) continue;
            if (!only.empty() || !e.is_directory()) { multiple = true; break; }
            only = e.path();
        }
        if (multiple || only.empty() || Lower(only.filename().wstring()) == L"modeldetails") return root;
        root = only;
    }
}
void MergeExisting(const fs::path& old, const fs::path& next, Pack pack, const std::unordered_set<std::wstring>& incoming) {
    if (!fs::exists(old)) return;
    PlainTree(old);
    for (const auto& e : fs::recursive_directory_iterator(old)) {
        auto dest = next / e.path().lexically_relative(old);
        if (e.is_directory()) fs::create_directories(dest);
        else {
            if (incoming.contains(AssetKey(pack, e.path()))) continue;
            if (e.path().filename() == L".redskies-pack-id") continue;
            fs::create_directories(dest.parent_path());
            std::error_code ec;
            fs::create_hard_link(e.path(), dest, ec); // unchanged local files need not consume another copy
            if (ec) fs::copy_file(e.path(), dest);
        }
    }
}
void Install(Pack pack, fs::path local, fs::path base) {
    fs::path stage;
    bool keep_stage = false;
    size_t files = 0;
    HANDLE install_lock = INVALID_HANDLE_VALUE;
    std::string error;
    try {
        Plain(base);
        auto parent = base / Folder(pack);
        Plain(parent);
        auto destination = parent / L"replacement";
        Plain(destination);
        fs::create_directories(parent);
        auto lock_path = parent / L".pack-install.lock";
        Plain(lock_path);
        install_lock = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr,
                                   OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        Require(install_lock != INVALID_HANDLE_VALUE, "Another installation is running, or the pack folder is not writable.");
        for (unsigned i = 0; i < 100; ++i) {
            auto candidate = parent / (L".pack-install-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(i));
            if (fs::create_directory(candidate)) { stage = candidate; break; }
        }
        Require(!stage.empty(), "Cannot create pack staging directory.");
        // Copy a local archive into staging as well, so it cannot change between validation and extraction.
        auto archive = stage / L"pack.archive";
        if (local.empty()) {
            bool ok = download::DriveFile(Id(pack), archive, [](uint64_t got, uint64_t total) {
                std::lock_guard guard(lock);
                state.received = got; state.total = total;
                return !cancelled.load();
            }, error);
            if (!ok) throw std::runtime_error(cancelled ? "Download cancelled." : error);
        } else {
            Set(Phase::Checking, "Copying local archive into staging...");
            fs::copy_file(local, archive);
        }
        Require(!cancelled, "Download cancelled.");
        Require(Magic(archive), "Not a ZIP, 7z or RAR archive. Drive may require sign-in or manual download; use Install from file.");
        Set(Phase::Checking, "Checking archive paths and entry types...");
        CheckArchive(archive, stage);
        Set(Phase::Extracting, "Extracting archive (this can take a while)...");
        auto extracted = stage / L"extracted";
        fs::create_directory(extracted);
        Require(Tar(L"-xf " + Quote(archive) + L" -C " + Quote(extracted), stage / L"extract.log"), "Extraction failed (unsupported format, damaged archive or insufficient disk space).");
        PlainTree(extracted);
        auto root = PayloadRoot(extracted, pack);
        auto next = stage / L"next", backup = stage / L"previous";
        fs::create_directory(next);
        Set(Phase::Installing, "Merging replacements; existing unmatched files are kept...");
        std::vector<fs::path> assets;
        std::unordered_set<std::wstring> incoming;
        for (const auto& e : fs::recursive_directory_iterator(root)) {
            if (!e.is_regular_file() || IsScratch(e.path().lexically_relative(root))) continue;
            auto key = AssetKey(pack, e.path());
            if (key.empty()) continue;
            incoming.insert(std::move(key));
            assets.push_back(e.path());
        }
        Require(!assets.empty(), "No compatible Red Skies replacement assets found in this archive.");
        MergeExisting(destination, next, pack, incoming);
        std::sort(assets.begin(), assets.end());
        for (const auto& source : assets) {
            auto rel = source.lexically_relative(root);
            auto name = Lower(source.filename().wstring());
            if (pack == Pack::Meshes && name == L"modeldetails.rsp") rel = fs::path(L"ModelDetails") / L"ModelDetails.rsp";
            if (pack == Pack::Meshes && name == L"nativelodaliases.rla") rel = L"NativeLodAliases.rla";
            auto target = next / rel;
            fs::create_directories(target.parent_path());
            if (fs::exists(target)) {
                Require(fs::is_regular_file(target), "Pack conflicts with an existing directory.");
                fs::remove(target); // detach hard link; never write through to the original pack
            }
            fs::rename(source, target); // same volume; no duplicate copy of the extracted asset
            ++files;
        }
        if (local.empty()) {
            std::ofstream marker(next / L".redskies-pack-id");
            marker << Id(pack) << '\n' << files << '\n';
            marker.close();
            Require(bool(marker), "Cannot write pack installation marker.");
        }
        bool had_old = fs::exists(destination);
        if (had_old) fs::rename(destination, backup);
        try { fs::rename(next, destination); }
        catch (...) {
            if (had_old) {
                std::error_code ec;
                fs::rename(backup, destination, ec);
                if (ec) { keep_stage = true; throw std::runtime_error("Could not restore previous pack; recover the previous folder from .pack-install-*."); }
            }
            throw;
        }
    } catch (const std::exception& e) { error = e.what(); }
    catch (...) { error = "Unknown installation error."; }
    std::error_code ec;
    if (!stage.empty() && !keep_stage) fs::remove_all(stage, ec);
    if (install_lock != INVALID_HANDLE_VALUE) CloseHandle(install_lock);
    std::lock_guard guard(lock);
    if (!error.empty()) { state.phase = Phase::Failed; state.message = error; }
    else {
        state.phase = Phase::Done; state.message = std::to_string(files) + " replacement files installed.";
        if (ec) state.message += " Staging cleanup failed; remove .pack-install-* when the game is closed.";
        pending_enable = true;
    }
}
} // namespace
State Status() { std::lock_guard guard(lock); return state; }
bool Busy() {
    auto p = Status().phase;
    return p == Phase::Downloading || p == Phase::Checking || p == Phase::Extracting || p == Phase::Installing;
}
void Join() { if (worker.joinable()) worker.join(); }
bool AlreadyInstalled(Pack pack) {
    try {
        auto root = app::ExeDir() / Folder(pack) / L"replacement";
        std::ifstream marker(root / L".redskies-pack-id");
        std::string id;
        size_t expected = 0;
        if (!std::getline(marker, id) || id != Id(pack) || !(marker >> expected) || !expected) return false;
        size_t count = 0;
        for (const auto& e : fs::recursive_directory_iterator(root))
            if (e.is_regular_file() && !IsScratch(e.path().lexically_relative(root)) && ValidAsset(pack, e.path()) && ++count >= expected) return true;
    } catch (...) {}
    return false;
}
void Cancel() { if (Status().phase == Phase::Downloading) cancelled = true; }
bool Start(Pack pack, const fs::path& local) {
    if (Busy()) return false;
    Join();
    cancelled = false;
    {
        std::lock_guard guard(lock);
        state = {local.empty() ? Phase::Downloading : Phase::Checking, pack, 0, 0, local.empty() ? "Downloading from Google Drive..." : "Preparing local archive..."};
        pending_enable = false;
    }
    try { worker = std::thread(Install, pack, local, app::ExeDir()); }
    catch (const std::exception& e) { Set(Phase::Failed, e.what()); return false; }
    return true;
}
bool TakeInstalled(Pack& pack) {
    std::lock_guard guard(lock);
    if (!pending_enable) return false;
    pending_enable = false; pack = state.pack; return true;
}
} // namespace asset_packs
