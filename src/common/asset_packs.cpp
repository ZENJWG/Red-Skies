#include "asset_packs.h"
#include "app/app.h"
#include "gpu/texturedumper.h"
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <vector>

namespace asset_packs {
namespace fs = std::filesystem;
namespace {
namespace tex = gpu::texturedumper;
const char* outputFolder = nullptr;
bool converting = false;
void Convert(const char* folder) {
    converting = true;
    tex::ConvertFolder(app::ExeDir() / "textures/replacement" / folder, app::Get().delete_source_pngs);
}
HANDLE process = nullptr;
HANDLE job = nullptr;  // non-inheritable, owns setup, the worker and its descendants
std::string message = "Idle";
fs::path Path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
}

void Cycle(std::string& selection, int direction) {
    std::vector<std::string> names{""};
    std::error_code ec;
    auto root = app::ExeDir() / "models";
    fs::create_directories(root, ec);
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        auto ext = it->path().extension().wstring();
        if (_wcsicmp(ext.c_str(), L".onnx") && _wcsicmp(ext.c_str(), L".pth") &&
            _wcsicmp(ext.c_str(), L".pt") && _wcsicmp(ext.c_str(), L".safetensors")) continue;
        auto name = it->path().filename().u8string();
        names.emplace_back(name.begin(), name.end());
    }
    std::sort(names.begin()+1, names.end());
    auto i = std::find(names.begin(), names.end(), selection) - names.begin();
    selection = names[(i + names.size() + (direction < 0 ? -1 : 1)) % names.size()];
    if (names.size() == 1) message = "No supported files in models";
}

void Stop() {
    if (!process) return;
    bool active = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(job);  // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE also covers abrupt game exit
    job = nullptr;
    DWORD code = 1;
    GetExitCodeProcess(process, &code);
    CloseHandle(process);
    process = nullptr;
    if (!active && !code && outputFolder) Convert(outputFolder);
    tex::SetTextureBuildActive(false);
    message = active ? "Stopped" : code ? "Failed - see refine.log" : "Ready";
}

bool Busy() { return process || converting; }

std::string Status() {
    if (converting) {
        const bool busy = tex::ConversionBusy();
        message = tex::ConversionStatus();
        converting = busy;
    }
    if (!process) return message;
    if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
        std::ifstream f(app::ExeDir() / "refine.status");
        std::string line;
        return std::getline(f, line) ? line : "Starting worker...";
    }
    Stop();
    return message;
}

void ConvertPngs() {
    Status();
    if (!process && !converting) Convert("generated");
}

void Start(bool meshes, bool materials, bool videos) {
    Status();
    if (process || converting) return;
    auto& s = app::Get();
    auto root = app::ExeDir();
    auto game = s.game_path.empty() ? app::DefaultGamePath() : Path(s.game_path);
    if (game.empty()) { message = "Select your game first"; return; }
    if (meshes && s.mesh_quality > 2) { message = "Choose Low, Medium or High under Normal models to build"; return; }
    auto script = root / "refine" / "setup.ps1";
    std::error_code ec;
    if (!fs::is_regular_file(script, ec)) { message = "Missing refine/setup.ps1"; return; }
    wchar_t system[MAX_PATH]{};
    if (!GetSystemDirectoryW(system, MAX_PATH)) { message = "Windows system directory unavailable"; return; }
    auto shell = fs::path(system) / "WindowsPowerShell" / "v1.0" / "powershell.exe";
    std::wstring cmd = L"powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File \"" +
                       script.wstring() + (meshes ? L"\" -Kind meshes -Game \"" : materials ? L"\" -Kind materials -Game \""
                                           : videos ? L"\" -Kind videos -Game \"" : L"\" -Kind textures -Game \"");
    cmd += game.lexically_normal().wstring();
    if (cmd.back() == L'\\') cmd += L"\\";
    cmd += L"\" -Quality " + std::to_wstring(s.mesh_quality);
    if (meshes) cmd += L" -LodQuality " + std::to_wstring(s.mesh_lod_quality);
    if (materials && s.material_replacements)
        cmd += s.local_textures ? L" -SourceMode processed" : L" -SourceMode manual";
    if (materials && s.material_ai) cmd += L" -MaterialAi " + std::to_wstring((std::min)(s.material_ai, 3u));
    if (!meshes && !materials) {  // textures and videos: the Clean and Upscale models
        if (s.clean_model.empty() && s.upscale_model.empty()) { message = "Select a model first"; return; }
        for (auto& name : {s.clean_model, s.upscale_model}) {
            if (!name.empty() && (Path(name).filename() != Path(name) || name.find('"') != name.npos)) {
                message = "Invalid model filename";
                return;
            }
        }
        if (!s.clean_model.empty()) cmd += L" -Clean \"" + (root / "models" / Path(s.clean_model)).wstring() + L"\"";
        if (!s.upscale_model.empty()) cmd += L" -Upscale \"" + (root / "models" / Path(s.upscale_model)).wstring() + L"\"";
    }
    fs::remove(root / "refine.status", ec);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    HANDLE owner = CreateJobObjectW(nullptr, nullptr);
    if (!owner || !SetInformationJobObject(owner, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        if (owner) CloseHandle(owner);
        message = "Could not create a managed refinement job";
        return;
    }
    // Suspend until attached so even very early children belong to this job.
    if (!CreateProcessW(shell.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                        nullptr, root.c_str(), &si, &pi)) {
        CloseHandle(owner);
        message = "Windows PowerShell unavailable";
        return;
    }
    if (!AssignProcessToJobObject(owner, pi.hProcess) || ResumeThread(pi.hThread) == DWORD(-1)) {
        TerminateProcess(pi.hProcess, ERROR_CANCELLED);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(owner);
        message = "Could not attach refinement worker to Red Skies";
        return;
    }
    CloseHandle(pi.hThread);
    job = owner;
    process = pi.hProcess;
    outputFolder = meshes || videos ? nullptr : materials ? "_materials" : "_local";
    tex::SetTextureBuildActive(!meshes && !videos);
    if (videos) s.replace_movies = true;  // each finished video plays from movies\replacement\_local
    else if (meshes) s.local_meshes = s.custom_meshes = true;
    else if (materials) {
        s.local_materials = s.material_maps = true;
        s.normal_only = false;
    }
    else s.local_textures = s.custom_textures = true;
    app::Save();
}
}
