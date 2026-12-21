#include "core/sampler.h"

#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/app.h"
#include "core/log.h"

namespace sampler {
namespace {

constexpr int kMaxThreads = 64;
constexpr int kMaxDepth = 64;
constexpr int kMaxModules = 512;
constexpr DWORD kReportMs = 15000;

struct Target {
    HANDLE handle = nullptr;
    DWORD id = 0;
    char name[40] = {};
};

// a module's .pdata, read once while no thread is paused: looking a frame up then takes no lock a paused thread
// could hold (RtlLookupFunctionEntry can)
struct Module {
    uintptr_t base = 0, end = 0;
    const RUNTIME_FUNCTION* table = nullptr;
    size_t count = 0;
    char name[64] = {};
};

std::mutex g_lock;
Target g_targets[kMaxThreads];
std::atomic<int> g_count{0};
std::once_flag g_start;

Module g_modules[kMaxModules];
int g_module_count = 0;

void LoadModules() {
    HMODULE mods[kMaxModules];
    DWORD bytes = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &bytes)) return;
    int n = std::min<int>(bytes / sizeof(HMODULE), kMaxModules);
    std::vector<Module> list;
    for (int i = 0; i < n; i++) {
        auto base = reinterpret_cast<uintptr_t>(mods[i]);
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) continue;
        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) continue;
        Module m;
        m.base = base;
        m.end = base + nt->OptionalHeader.SizeOfImage;
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (dir.VirtualAddress && dir.Size) {
            m.table = reinterpret_cast<const RUNTIME_FUNCTION*>(base + dir.VirtualAddress);
            m.count = dir.Size / sizeof(RUNTIME_FUNCTION);
        }
        char path[MAX_PATH] = {};
        GetModuleFileNameA(mods[i], path, MAX_PATH);
        const char* slash = std::strrchr(path, '\\');
        std::snprintf(m.name, sizeof(m.name), "%s", slash ? slash + 1 : path);
        list.push_back(m);
    }
    std::sort(list.begin(), list.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
    g_module_count = int(list.size());
    for (int i = 0; i < g_module_count; i++) g_modules[i] = list[i];
}

const Module* FindModule(uintptr_t pc) {
    int lo = 0, hi = g_module_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const Module& m = g_modules[mid];
        if (pc < m.base) hi = mid - 1;
        else if (pc >= m.end) lo = mid + 1;
        else return &m;
    }
    return nullptr;
}

const RUNTIME_FUNCTION* FindFunction(const Module& m, uintptr_t pc) {
    if (!m.table) return nullptr;
    const DWORD rva = DWORD(pc - m.base);
    size_t lo = 0, hi = m.count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const RUNTIME_FUNCTION& f = m.table[mid];
        if (rva < f.BeginAddress) hi = mid;
        else if (rva >= f.EndAddress) lo = mid + 1;
        else return &f;
    }
    return nullptr;
}

// the start of the function holding pc (pc itself when nothing says), for grouping samples by function
uintptr_t FunctionStart(uintptr_t pc) {
    const Module* m = FindModule(pc);
    if (!m) return pc;
    const RUNTIME_FUNCTION* f = FindFunction(*m, pc);
    if (!f) return pc;
    // chained entries (a function's split parts) lead back to the primary
    for (int i = 0; i < 8; i++) {
        auto* info = reinterpret_cast<const uint8_t*>(m->base + f->UnwindData);
        if (!(info[0] >> 3 & UNW_FLAG_CHAININFO)) break;
        const uint8_t codes = info[2];
        f = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((codes + 1) & ~1) * 2);
    }
    return m->base + f->BeginAddress;
}

// walks the paused thread's stack: no allocation, no locks
int Walk(CONTEXT ctx, uintptr_t* out) {
    int n = 0;
    while (n < kMaxDepth) {
        const uintptr_t pc = ctx.Rip;
        if (pc < 0x10000) break;
        out[n++] = pc;
        const Module* m = FindModule(pc);
        if (!m) break;
        const RUNTIME_FUNCTION* f = FindFunction(*m, pc);
        if (!f) {
            // a leaf: the return address is on top of the stack (only trusted for the frame the thread was paused in)
            if (n > 1 || (ctx.Rsp & 7)) break;
            ctx.Rip = *reinterpret_cast<const uintptr_t*>(ctx.Rsp);
            ctx.Rsp += 8;
        } else {
            void* handler_data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, m->base, pc, const_cast<PRUNTIME_FUNCTION>(f), &ctx, &handler_data,
                             &frame, nullptr);
        }
        if (ctx.Rip == pc && n > 1) break;
    }
    return n;
}

// a stack that unwinds into nonsense must not take the game down
int SafeWalk(const CONTEXT& ctx, uintptr_t* out) {
    __try {
        return Walk(ctx, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

struct Counts {
    uint64_t samples = 0;
    std::unordered_map<uintptr_t, uint32_t> self, total;
};

std::string Name(uintptr_t addr) {
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    const Module* m = FindModule(addr);
    char text[400];
    if (SymFromAddr(GetCurrentProcess(), addr, &disp, sym)) {
        if (disp) std::snprintf(text, sizeof(text), "%s!%s+0x%llx", m ? m->name : "?", sym->Name, (unsigned long long)disp);
        else std::snprintf(text, sizeof(text), "%s!%s", m ? m->name : "?", sym->Name);
    } else if (m) {
        std::snprintf(text, sizeof(text), "%s+0x%llx", m->name, (unsigned long long)(addr - m->base));
    } else {
        std::snprintf(text, sizeof(text), "0x%llx", (unsigned long long)addr);
    }
    return text;
}

void Report(const char* thread, const Counts& c) {
    if (c.samples < 50) return;
    auto top = [&](const std::unordered_map<uintptr_t, uint32_t>& map, const char* kind, size_t count) {
        std::vector<std::pair<uintptr_t, uint32_t>> v(map.begin(), map.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        if (v.size() > count) v.resize(count);
        for (const auto& [addr, n] : v) {
            const double pct = 100.0 * n / double(c.samples);
            if (pct < 0.5) break;
            LOGR("profile %s %s %5.1f%% %s", thread, kind, pct, Name(addr).c_str());
        }
    };
    LOGR("profile %s: %llu samples", thread, (unsigned long long)c.samples);
    top(c.self, "self ", 30);
    top(c.total, "total", 40);
}

void Run() {
    // nothing (no symbols loaded) until the setting is on
    while (!app::Get().cpu_profile) Sleep(1000);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    LoadModules();
    LOGR("profile: sampler ready (%d modules), samples while cpu_profile is on", g_module_count);
    std::vector<Counts> counts(kMaxThreads);
    uintptr_t stack[kMaxDepth];
    std::unordered_set<uintptr_t> seen;
    DWORD last_report = GetTickCount();
    DWORD last_modules = last_report;
    for (;;) {
        if (!app::Get().cpu_profile) {
            Sleep(500);
            last_report = GetTickCount();
            continue;
        }
        Sleep(1);
        const int n = g_count.load(std::memory_order_acquire);
        for (int i = 0; i < n; i++) {
            Target& t = g_targets[i];
            if (!t.handle) continue;
            if (SuspendThread(t.handle) == DWORD(-1)) {
                t.handle = nullptr;
                continue;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            int depth = 0;
            if (GetThreadContext(t.handle, &ctx)) depth = SafeWalk(ctx, stack);
            ResumeThread(t.handle);
            if (!depth) continue;
            Counts& c = counts[i];
            c.samples++;
            seen.clear();
            for (int k = 0; k < depth; k++) {
                const uintptr_t f = FunctionStart(k ? stack[k] - 1 : stack[k]);
                if (!k) c.self[f]++;
                if (seen.insert(f).second) c.total[f]++;
            }
        }
        const DWORD now = GetTickCount();
        if (now - last_modules > 2000) {
            LoadModules();  // DLLs loaded since (the vendor upscalers, the driver's)
            SymRefreshModuleList(GetCurrentProcess());
            last_modules = now;
        }
        if (now - last_report >= kReportMs) {
            LOGR("profile: the last %.0f s", (now - last_report) / 1000.0);
            for (int i = 0; i < n; i++) {
                if (counts[i].samples) Report(g_targets[i].name, counts[i]);
                counts[i] = Counts{};
            }
            last_report = now;
        }
    }
}

}  // namespace

// threads register as they start, before settings.toml may be read: all are kept, and the sampler waits for the
// setting
void Register(const char* name) {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        const int n = g_count.load();
        if (n >= kMaxThreads) return;
        Target& t = g_targets[n];
        HANDLE h = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                             THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
            return;
        t.handle = h;
        t.id = GetCurrentThreadId();
        std::snprintf(t.name, sizeof(t.name), "%s", name);
        g_count.store(n + 1, std::memory_order_release);
    }
    std::call_once(g_start, [] { std::thread(Run).detach(); });
}

}  // namespace sampler
