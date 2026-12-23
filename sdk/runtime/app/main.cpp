// the host: window, message loop, crash dumps; the game is described by app::kGame
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cwchar>
#include <mutex>
#include <thread>

#include <imgui.h>
#include <backends/imgui_impl_win32.h>

#include "app/app.h"
#include "audio/audio.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "image_symbols.h"
#include "kernel/kernel.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace app {

namespace {

HWND g_hwnd = nullptr;
constexpr UINT kApplyDisplay = WM_APP + 1, kOpenWindow = WM_APP + 2;
bool g_mode_changed = false;
bool g_apply_posted = false;  // a display apply is waiting in the queue or running

// crash dump in CrashDumps beside the exe
LONG WINAPI WriteCrashDump(EXCEPTION_POINTERS* e) {
    // handing over to the next process (a level or the menus: the Xbox rebooted there): the game's other threads run
    // on while this one is torn down, and one of them faults on what is already gone. That is no crash to report: a
    // 133 MB dump each time slowed every loading screen and filled the disk, and this window closed before the next
    // one showed. The thread is parked; the handover ends the process as it would have
    if (kernel::g_relaunching.load() && kernel::Current()) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) {
            LOGR("relaunch: a game thread faulted during the handover (exception %08lX); parked",
                 e && e->ExceptionRecord ? e->ExceptionRecord->ExceptionCode : 0ul);
            logx::Flush();
        }
        for (;;) Sleep(INFINITE);
    }
    // the dump holds no guest memory: the guest registers and return addresses go to the log
    if (kernel::Thread* t = kernel::Current(); e && t && t->ctx) {
        auto* r = e->ExceptionRecord;
        LOGE("exception %08lX at %p on guest thread %X", r->ExceptionCode, r->ExceptionAddress, t->id);
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
            uint64_t va = r->ExceptionInformation[1], g = uint64_t(reinterpret_cast<uintptr_t>(kernel::g_base));
            LOGE("  %s %llX, guest %08llX", r->ExceptionInformation[0] ? "write" : "read", (unsigned long long)va,
                 (unsigned long long)(va - g));
        }
        kernel::LogGuestStack(*t->ctx, 256);
    }
    auto dir = ExeDir() / "CrashDumps";
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"%ls.%04u.%02u.%02u_%02u.%02u.%02u.dmp", kGame.name, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
             t.wSecond);
    HANDLE f = CreateFileW((dir / name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
    MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), e, FALSE};
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                      MINIDUMP_TYPE(MiniDumpWithDataSegs | MiniDumpWithHandleData | MiniDumpWithThreadInfo |
                                    MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory),
                      e ? &info : nullptr, nullptr, nullptr);
    CloseHandle(f);
    logx::Flush();
    return EXCEPTION_CONTINUE_SEARCH;
}

void DumpThreads() {
    gpu::g_capture = true;
    for (auto& t : kernel::Threads())
        if (t->ctx) {
            LOGI("thread %X", t->id);
            kernel::LogGuestStack(*t->ctx, 32);
        }
}

// window thread only
void ApplyNow() {
    const Settings& s = Get();
    HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    if (g_mode_changed) {
        ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
        g_mode_changed = false;
    }
    Mode out = Output();
    LONG_PTR visible = IsWindowVisible(g_hwnd) ? WS_VISIBLE : 0;  // a window held back for a splash or handover stays so
    DEVMODEW desktop{};
    desktop.dmSize = sizeof(desktop);
    EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &desktop);
    // the desktop's own size is no mode change: switching to it anyway blanks the screen for nothing
    if (s.display_mode == DisplayMode::Fullscreen && s.width && s.height &&
        (s.width != desktop.dmPelsWidth || s.height != desktop.dmPelsHeight)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        dm.dmPelsWidth = s.width;
        dm.dmPelsHeight = s.height;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        g_mode_changed = ChangeDisplaySettingsExW(mi.szDevice, &dm, nullptr, CDS_FULLSCREEN, nullptr) == DISP_CHANGE_SUCCESSFUL;
        GetMonitorInfoW(mon, &mi);
    }
    if (s.display_mode == DisplayMode::Windowed) {
        RECT r{0, 0, LONG(out.width), LONG(out.height)};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        int w = r.right - r.left, h = r.bottom - r.top;
        const RECT& a = mi.rcWork;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | visible);
        SetWindowPos(g_hwnd, HWND_NOTOPMOST, a.left + (a.right - a.left - w) / 2, a.top + (a.bottom - a.top - h) / 2, w, h,
                     SWP_FRAMECHANGED);
    } else {
        const RECT& m = mi.rcMonitor;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_POPUP | visible);
        SetWindowPos(g_hwnd, HWND_NOTOPMOST, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED);
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    {
        std::lock_guard lock(UiLock());
        if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    }
    if (intptr_t result = 0; kGame.message && kGame.message(hwnd, msg, wp, lp, &result)) return result;
    // the screenshot key (screenshot_key), on its first press, not the auto-repeat; Print Screen sends only its release
    if (const uint32_t key = Get().screenshot_key; wp == key) {
        const bool down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lp & (1 << 30));
        const bool up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
        if (key == VK_SNAPSHOT ? up : down) gpu::g_screenshot = true;
    }
    switch (msg) {
        case WM_KEYDOWN:
            // the threads' stacks to the log: F3, or Ctrl+F3 while F3 is the screenshot key
            if (wp == VK_F3 && (Get().screenshot_key != VK_F3 || (GetKeyState(VK_CONTROL) & 0x8000))) DumpThreads();
            if (wp == VK_F12 && !(lp & (1 << 30))) gpu::g_screenshot = true;  // first press, not the auto-repeat
            if (wp == VK_F4 && !(lp & (1 << 30))) gpu::g_rt_toggle = true;
            if (wp == VK_F6 && !(lp & (1 << 30))) gpu::g_sky_toggle = true;
            if (wp == VK_F11 && !(lp & (1 << 30))) gpu::g_water_toggle = true;
            if (wp == Get().vanilla_key && !(lp & (1 << 30))) RequestVanillaToggle();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                // a changed display mode steps aside for the desktop, minimized, and comes back on return; not while
                // handing over to the next instance, which runs in the same mode
                if (g_mode_changed && !kernel::g_relaunching) {
                    MONITORINFOEXW mi{};
                    mi.cbSize = sizeof(mi);
                    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
                    ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
                    g_mode_changed = false;
                    ShowWindow(hwnd, SW_MINIMIZE);
                }
            } else if (Get().display_mode == DisplayMode::Fullscreen && Get().width && Get().height && !g_mode_changed &&
                       IsWindowVisible(hwnd) && !g_apply_posted) {
                // once: restoring the window activates it again from inside the apply, and a second apply switched
                // the mode back and forth, after which presents were not taken for a while (the game stood still
                // until the next alt-tab)
                g_apply_posted = true;
                PostMessageW(hwnd, kApplyDisplay, 0, 0);
            }
            break;
        case kApplyDisplay:
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            ApplyNow();
            g_apply_posted = false;
            return 0;
        case kOpenWindow:
            CloseSplash();
            if (wp) ApplyNow();
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

std::filesystem::path ExeDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p).parent_path();
}

int Instance() {
    static const int n = [] {
        const wchar_t* p = std::wcsstr(GetCommandLineW(), L"--instance");
        return p ? std::max(0, std::min(8, _wtoi(p + 10))) : 0;
    }();
    return n;
}

void* Window() { return g_hwnd; }

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

void ApplyDisplay() { PostMessageW(g_hwnd, kApplyDisplay, 0, 0); }
void OpenGameWindow(bool apply) { SendMessageW(g_hwnd, kOpenWindow, apply, 0); }

namespace {

// the game window's monitor's refresh rate, read again each second (a mode change, a move to another monitor); 0
// when unreadable
uint32_t RefreshRate() {
    // asked by the pacing (the game's thread) and the FPS overlay (the render thread)
    static std::atomic<uint32_t> rate{0};
    static std::atomic<ULONGLONG> next{0};
    if (ULONGLONG now = GetTickCount64(); now >= next.load(std::memory_order_relaxed)) {
        next.store(now + 1000, std::memory_order_relaxed);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        rate = GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi) &&
                       EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1
                   ? mode.dmDisplayFrequency
                   : 0;
    }
    return rate;
}

}  // namespace

namespace {
std::atomic<uint32_t> g_generated{0};
std::atomic<bool> g_driver_limits{false};
std::mutex g_latency_status_lock;
std::string g_latency_status;
}  // namespace

void SetGeneratedFrames(uint32_t n) { g_generated.store(n, std::memory_order_relaxed); }
void SetDriverLimits(bool on) { g_driver_limits.store(on, std::memory_order_relaxed); }
void SetLatencyStatus(const std::string& s) {
    std::lock_guard<std::mutex> l(g_latency_status_lock);
    g_latency_status = s;
}
std::string LatencyStatus() {
    std::lock_guard<std::mutex> l(g_latency_status_lock);
    return g_latency_status;
}

// ---------------------------------------------------------------------------------------------------------------------
// Frame pacing. The approach follows Special K's frame rate limiter (studied for its technique, no code taken; it is
// GPL, as Red Skies now is too): the Windows timer at its finest, the process kept out of power throttling, a high
// resolution waitable timer for most of the wait and a spin for the last moment, and a schedule of absolute deadlines
// from a fixed start, so a late frame skips the slots it missed instead of rushing the next ones through
namespace {

using NtQueryTimerResolutionFn = LONG(NTAPI*)(PULONG minimum, PULONG maximum, PULONG current);
using NtSetTimerResolutionFn = LONG(NTAPI*)(ULONG desired, BOOLEAN set, PULONG current);
double g_timer_ms = 1.0;  // the Windows timer's period now (timeBeginPeriod(1) at start)

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

// the finest timer the system offers (usually 0.5 ms) for the whole process, or back to timeBeginPeriod's 1 ms
void SetTimerResolution(bool finest) {
    static auto ntdll = GetModuleHandleW(L"ntdll.dll");
    static auto query = reinterpret_cast<NtQueryTimerResolutionFn>(GetProcAddress(ntdll, "NtQueryTimerResolution"));
    static auto set = reinterpret_cast<NtSetTimerResolutionFn>(GetProcAddress(ntdll, "NtSetTimerResolution"));
    static bool requested = false;
    if (!query || !set) return;
    ULONG lo = 0, hi = 0, cur = 0;  // in 100 ns units; "maximum" resolution is the shortest period
    if (query(&lo, &hi, &cur) < 0) return;
    if (finest != requested) {
        set(hi, finest ? TRUE : FALSE, &cur);
        requested = finest;
    }
    if (query(&lo, &hi, &cur) >= 0 && cur) g_timer_ms = double(cur) / 10000.0;
}

// Windows 11 may run a background or occluded game at reduced speed (EcoQoS) and ignore its timer resolution:
// both turned off, or handed back to the system
void SetPowerThrottling(bool off) {
    PROCESS_POWER_THROTTLING_STATE p{};
    p.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    p.ControlMask = off ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION : 0;
    p.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &p, sizeof(p));
}

// the process settings, applied when one changes (the Frame pacing page applies them at once)
void ApplyProcessSettings() {
    const Settings& s = Get();
    static int timer = -1, priority = -1;
    if (int(s.timer_resolution) != timer) {
        timer = s.timer_resolution;
        SetTimerResolution(s.timer_resolution);
        SetPowerThrottling(s.timer_resolution);
        LOGR("frame pacing: Windows timer %.2f ms, power throttling %s", g_timer_ms,
             s.timer_resolution ? "off" : "as Windows decides");
    }
    if (int(s.high_priority) != priority) {
        priority = s.high_priority;
        SetPriorityClass(GetCurrentProcess(), s.high_priority ? ABOVE_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
    }
}

LONGLONG Qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
LONGLONG QpcFrequency() {
    static LONGLONG f = [] {
        LARGE_INTEGER t;
        QueryPerformanceFrequency(&t);
        return t.QuadPart;
    }();
    return f;
}

// waits until the deadline: a high resolution waitable timer (Windows 10 1803 and later; else an ordinary one) for all
// but the last moment, whose length follows the timer's precision, then a spin
void WaitUntil(LONGLONG deadline) {
    static HANDLE timer = [] {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        return h ? h : CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }();
    const double freq = double(QpcFrequency());
    for (;;) {
        double ms = double(deadline - Qpc()) * 1000.0 / freq;
        // sleep only when the wait is well over the timer's period, and wake with a margin of about three periods (or
        // a third of the wait) to spin out: a timer can wake late, never early enough to matter
        if (!timer || ms < g_timer_ms * 2.875) break;
        double sleep_ms = std::min(ms - g_timer_ms * 3.33, ms * 0.66);
        if (sleep_ms <= 0.0) break;
        LARGE_INTEGER due;
        due.QuadPart = -LONGLONG(sleep_ms * 10000.0);  // relative, in 100 ns units
        if (!SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) break;
        WaitForSingleObject(timer, INFINITE);
    }
    while (Qpc() < deadline) YieldProcessor();
}

// the fps cap Pace holds, and the log of its changes
uint32_t CapNow(bool log) {
    const Settings& s = Get();
    uint32_t cap = s.fps_cap;
    if (cap == kFpsCapRefresh) cap = RefreshRate();
    const uint32_t r = RefreshRate();
    if (uint32_t gen = g_generated.load(std::memory_order_relaxed); gen && r) {
        uint32_t fg_cap = std::max(20u, uint32_t(double(r) * 0.95 / double(gen + 1)));
        static uint32_t logged = 0;
        if (log && fg_cap != logged && (!cap || fg_cap < cap)) {
            logged = fg_cap;
            LOGR("frame generation: rendered frames capped at %u fps (%u Hz display, %u frames shown for each)",
                 fg_cap, r, gen + 1);
        }
        cap = cap ? std::min(cap, fg_cap) : fg_cap;
    } else if (s.vrr_cap && s.vsync && r > 60) {
        // a variable refresh display with VSync: a few frames under the refresh, so frames never queue behind VSync
        // (the cap NVIDIA Reflex chooses with G-SYNC: 157 at 165 Hz, 138 at 144, 224 at 240)
        uint32_t vrr = r - r * r / 3600;
        static uint32_t logged = 0;
        if (log && vrr != logged && (!cap || vrr < cap)) {
            logged = vrr;
            LOGR("frame pacing: variable refresh cap %u fps (%u Hz display)", vrr, r);
        }
        cap = cap ? std::min(cap, vrr) : vrr;
    }
    return cap;
}

}  // namespace

void BoostThread() {
    using AvSetFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    using AvRevertFn = BOOL(WINAPI*)(HANDLE);
    static HMODULE avrt = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static auto set = avrt ? reinterpret_cast<AvSetFn>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW")) : nullptr;
    static auto revert = avrt ? reinterpret_cast<AvRevertFn>(GetProcAddress(avrt, "AvRevertMmThreadCharacteristics")) : nullptr;
    thread_local HANDLE task = nullptr;
    const bool want = Get().mmcss;
    if (want == (task != nullptr) || !set || !revert) return;
    if (want) {
        DWORD index = 0;
        task = set(L"Games", &index);
        if (!task) LOG_FIRST(2, "frame pacing: MMCSS refused the thread (%lu)", GetLastError());
    } else {
        revert(task);
        task = nullptr;
    }
}

uint32_t DisplayRefresh() { return RefreshRate(); }

uint32_t PacedFps() { return CapNow(false); }

void Pace() {
    ApplyProcessSettings();
    BoostThread();
    const uint32_t cap = CapNow(true);
    static LONGLONG start = 0;
    static int64_t frames = 0;
    static uint32_t scheduled = 0;  // the cap the schedule was made for
    const LONGLONG now = Qpc();
    if (!cap || g_driver_limits.load(std::memory_order_relaxed)) {
        scheduled = 0;
        return;
    }
    const double period = double(QpcFrequency()) / double(cap);
    if (cap != scheduled) {  // a new cap (or the first frame): the schedule starts here
        scheduled = cap;
        start = now;
        frames = 0;
        return;
    }
    frames++;
    LONGLONG deadline = start + LONGLONG(double(frames) * period);
    if (now >= deadline) {
        // late: the slots it missed are skipped and the phase is kept, so the next frame waits for its own slot
        // instead of following at once; over a second behind (a load), the schedule starts afresh
        double behind = double(now - deadline) / period;
        if (behind > double(cap)) {
            start = now;
            frames = 0;
        } else {
            frames += int64_t(behind);
        }
        return;
    }
    WaitUntil(deadline);
}

namespace {
std::mutex g_rt_status_lock;
std::string g_rt_status;
}  // namespace
void SetRtStatus(const std::string& s) {
    std::lock_guard<std::mutex> l(g_rt_status_lock);
    g_rt_status = s;
}
std::string RtStatus() {
    std::lock_guard<std::mutex> l(g_rt_status_lock);
    return g_rt_status;
}


}  // namespace app

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    SetUnhandledExceptionFilter(app::WriteCrashDump);
    std::signal(SIGABRT, [](int) { app::WriteCrashDump(nullptr); });
    timeBeginPeriod(1);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // one log a session: a relaunch into another image carries on its predecessor's
    bool relaunched = std::wcsstr(GetCommandLineW(), L"--relaunched") != nullptr;
    std::string log = app::kGame.log;
    if (app::Instance() > 1) log += "-" + std::to_string(app::Instance());
    // a setup step the game runs without a window (RecompLauncher's --prepare, a game's own tool flags) may run
    // beside the game: its own log, so it neither rotates nor truncates the game's
    const wchar_t* cmd = GetCommandLineW();
    if (std::wcsstr(cmd, L"--prepare") || std::wcsstr(cmd, L"--dump-game"))
        log += "-setup";
    // settings first: Diagnostics and logs off leaves the log files untouched (neither rotated nor created)
    app::Load();
    logx::Init((app::ExeDir() / "logs").string(), log, relaunched);
    if (app::kGame.init) app::kGame.init();
    if (relaunched && !logx::kVerbose) LOGR("Relaunched: %s", IMAGE_XBE);
    else app::LogSystem();

    app::GameFiles game;
    if (!app::FindGame(game)) return 1;
    if (!app::PrepareGameCode(game)) return 1;
    audio::PrepareOutput();

    bool splash = app::OpenSplash(), handover = app::StartHandover();

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = app::WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = app::kGame.name;
    RegisterClassExW(&wc);
    app::g_hwnd = CreateWindowExW(0, wc.lpszClassName, app::kGame.title, WS_POPUP, 0, 0, 1280, 720,
                                  nullptr, nullptr, inst, nullptr);
    // behind a splash the window stays hidden until the game's first frame; handed over, it is set up hidden
    if (handover) {
        app::ApplyNow();
    } else if (!splash) {
        app::ApplyNow();
        ShowWindow(app::g_hwnd, SW_SHOW);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplWin32_Init(app::g_hwnd);

    input::Init();
    if (app::kGame.window) app::kGame.window(app::g_hwnd);
    std::wstring hdd = app::Instance() > 1 ? L"hdd" + std::to_wstring(app::Instance()) : L"hdd";
    if (app::Instance())
        SetWindowTextW(app::g_hwnd, (std::wstring(app::kGame.title) + L" [" + std::to_wstring(app::Instance()) + L"]").c_str());
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), (app::ExeDir() / hdd).string())) {
        MessageBoxW(app::g_hwnd, L"The game failed to start, see the log in the logs folder.", app::kGame.short_title,
                    MB_ICONERROR);
        return 1;
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (app::g_mode_changed) ChangeDisplaySettingsW(nullptr, 0);
    logx::Flush();
    kernel::Shutdown(0);
}
