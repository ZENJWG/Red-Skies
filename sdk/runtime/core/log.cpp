#include "core/log.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace logx {

#ifdef NDEBUG
const bool kVerbose = [] {
    const char* v = std::getenv("XBE_LOG");
    return v && *v && *v != '0';
}();
#endif

// Lines are formatted on the thread that writes them and queued; one writer thread does the file and console I/O, so
// the game and render threads never wait on the disk. Error lines are written at once (with whatever is queued ahead
// of them) and flushed, and Flush() empties the queue, so a crash or a relaunch loses nothing.
static std::mutex g_mutex;              // the queue and the state below
static std::timed_mutex g_io;           // the file; always taken before g_mutex
static std::condition_variable g_wake;
static FILE* g_file = nullptr;
static std::string g_path;
static std::string g_pending;           // queued lines
static std::thread g_writer;
static bool g_writer_up = false, g_stop = false;
static uint64_t g_dropped = 0;          // lines not queued: the writer was behind or the session cap was reached
static std::atomic<uint64_t> g_written{0};  // bytes written to the file this session
static bool g_capped = false;
static auto g_start = std::chrono::steady_clock::now();

constexpr size_t kMaxPending = 4u << 20;        // queued bytes at most; past this, non-error lines are counted, not kept
constexpr uint64_t kSessionCap = 64ull << 20;   // file bytes per session past which only error lines are written

// stderr is mirrored when it shows somewhere: a console or a redirected file. A pipe nobody reads fills and then
// blocks the writer, so a pipe gets lines only in a verbose run; with no stderr at all (the usual windowed run)
// nothing is mirrored
static const bool g_mirror = [] {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    DWORD type = GetFileType(h);
    return type == FILE_TYPE_CHAR || type == FILE_TYPE_DISK || (type == FILE_TYPE_PIPE && kVerbose);
#else
    return true;
#endif
}();

constexpr int kKeep = 30;          // debug: runs kept
constexpr int kKeepReleases = 3;   // release: earlier sessions kept

// <drive>:\Users\<name>\ and, under Wine/Proton, <drive>:\home\<name>\ (either slash, any case) get <user> for the
// name, so a log players post shows no Windows or Linux user name; other paths stay as they are
static std::string NoUserName(std::string text) {
    auto slash = [](char c) { return c == '\\' || c == '/'; };
    for (size_t at = 0; (at = text.find(':', at)) != std::string::npos; at++) {
        size_t dir = at + 1, len = 0;
        if (dir < text.size() && slash(text[dir])) {
            if (_strnicmp(text.c_str() + dir + 1, "Users", 5) == 0) len = 5;
            else if (_strnicmp(text.c_str() + dir + 1, "home", 4) == 0) len = 4;
        }
        if (!len || dir + len + 2 > text.size() || !slash(text[dir + len + 1])) continue;
        // the name runs to the next separator (names may hold quotes: O'Neil); a quote closing the line stays
        size_t name = dir + len + 2, end = text.find_first_of("\\/", name);
        if (end == std::string::npos) {
            end = text.size();
            while (end > name && (text[end - 1] == '\'' || text[end - 1] == '"')) end--;
        }
        if (end > name) text.replace(name, end - name, "<user>");
    }
    return text;
}

// the run number of prefix_NNN.log, 0 for another name
static int RunNumber(const fs::path& file, const std::string& prefix) {
    std::string name = file.filename().string();
    if (file.extension() != ".log" || name.size() <= prefix.size() + 1 || name.compare(0, prefix.size() + 1, prefix + "_"))
        return 0;
    return std::atoi(name.c_str() + prefix.size() + 1);
}

void Init(const std::string& dir, const std::string& prefix, bool append) {
    std::lock_guard<std::timed_mutex> io(g_io);
    std::lock_guard<std::mutex> lock(g_mutex);
    std::error_code ec;
    if (!Enabled()) {
        // logs off: nothing rotated or created; turning them on later appends here
        g_path = (fs::path(dir) / (prefix + ".log")).string();
        return;
    }
    fs::create_directories(dir, ec);
    if (!kVerbose) {
        g_path = (fs::path(dir) / (prefix + ".log")).string();
        // a new session keeps the last kKeepReleases ones as prefix.1.log (newest) to prefix.N.log
        if (!append && fs::exists(g_path, ec)) {
            auto old = [&](int i) { return fs::path(dir) / (prefix + "." + std::to_string(i) + ".log"); };
            fs::remove(old(kKeepReleases), ec);
            for (int i = kKeepReleases - 1; i >= 1; i--) fs::rename(old(i), old(i + 1), ec);
            fs::rename(g_path, old(1), ec);
            // not moved aside (open in an editor, say): carry on after it rather than wipe it
            if (ec) append = true;
        }
        g_file = std::fopen(g_path.c_str(), append ? "a" : "w");
        return;
    }
    std::vector<std::pair<int, fs::path>> runs;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (int n = RunNumber(e.path(), prefix)) runs.emplace_back(n, e.path());
    std::sort(runs.begin(), runs.end());
    for (size_t i = 0; i + kKeep <= runs.size(); i++) fs::remove(runs[i].second, ec);
    char name[256];
    std::snprintf(name, sizeof(name), "%s_%03d.log", prefix.c_str(), runs.empty() ? 1 : runs.back().first + 1);
    g_path = (fs::path(dir) / name).string();
    g_file = std::fopen(g_path.c_str(), "w");
}

const std::string& Path() { return g_path; }

// writes bytes to the file and the console mirror; the caller holds g_io
static void Emit(const char* data, size_t n) {
    if (!n) return;
    if (g_file) std::fwrite(data, 1, n, g_file);
    if (g_mirror) std::fwrite(data, 1, n, stderr);
}

// with g_io held: takes what is queued and writes it
static void DrainLocked(std::string& chunk) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        chunk.swap(g_pending);
    }
    Emit(chunk.data(), chunk.size());
    chunk.clear();
}

static void WriterLoop() {
    std::string chunk;
    chunk.reserve(64 << 10);
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_wake.wait(lock, [] { return g_stop || !g_pending.empty(); });
            if (g_stop && g_pending.empty()) return;
        }
        // a short pause gathers a burst (a level loading) into one write
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::lock_guard<std::timed_mutex> io(g_io);
        DrainLocked(chunk);
        // the file is flushed after each batch, so it stays current while the game runs and nothing waits on it
        if (g_file) std::fflush(g_file);
        if (g_mirror) std::fflush(stderr);
    }
}

static void StopWriter() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_writer_up) return;
        g_stop = true;
    }
    g_wake.notify_one();
    if (g_writer.joinable()) g_writer.join();
    Flush();
}

// with g_mutex held
static void StartWriterLocked() {
    if (g_writer_up) return;
    g_writer_up = true;
    g_writer = std::thread(WriterLoop);
#ifdef _WIN32
    SetThreadDescription(g_writer.native_handle(), L"log writer");
#endif
    std::atexit(StopWriter);
}

void SetEnabled(bool on) {
    std::lock_guard<std::timed_mutex> io(g_io);
    std::string chunk;
    if (!on) DrainLocked(chunk);  // lines from before the switch still reach the file
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_enabled.exchange(on) == on) return;
    if (!on) {
        if (g_file) std::fclose(g_file);
        g_file = nullptr;
    } else if (!g_file && !g_path.empty()) {
        std::error_code ec;
        fs::create_directories(fs::path(g_path).parent_path(), ec);
        g_file = std::fopen(g_path.c_str(), "a");
    }
}

// true when text holds a path that NoUserName would change (a drive or root followed by a slash)
static bool MayHoldUserPath(const char* text) {
    for (const char* p = std::strchr(text, ':'); p; p = std::strchr(p + 1, ':'))
        if (p[1] == '\\' || p[1] == '/') return true;
    return false;
}

void Write(Level lv, const char* fmt, ...) {
    if (!Enabled() || (!kVerbose && lv < Level::Error)) return;
    if (!g_file && !g_mirror) return;  // nowhere to write (before Init with no console, say)
    char msg[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    const char* text = msg;
    std::string cleaned;
    if (MayHoldUserPath(msg)) {
        cleaned = NoUserName(msg);
        text = cleaned.c_str();
    }
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    static const char* names[] = {"debug", "info", "warn", "error", "info"};
    char line[4300];
    int n;
    if (kVerbose) {
        auto tid = std::hash<std::thread::id>()(std::this_thread::get_id()) & 0xFFFF;
        n = std::snprintf(line, sizeof(line), "[%9.3f] [%s] [t%04zx] %s\n", t, names[int(lv)], size_t(tid), text);
    } else {
        n = std::snprintf(line, sizeof(line), "[%9.3f] %s%s\n", t, lv == Level::Error ? "error: " : "", text);
    }
    if (n <= 0) return;
    n = std::min(n, int(sizeof(line)) - 1);
    line[n - 1] = '\n';  // a cut line still ends its line

    if (lv == Level::Error) {
        // written now, after the lines queued ahead of it, and flushed: a crash right after keeps it. A writer stuck
        // on a fault in the middle of a batch is waited for a moment only
        std::unique_lock<std::timed_mutex> io(g_io, std::chrono::milliseconds(500));
        std::string chunk;
        if (io.owns_lock()) DrainLocked(chunk);
        Emit(line, size_t(n));
        g_written += uint64_t(n);
        if (g_file) std::fflush(g_file);
        if (g_mirror) std::fflush(stderr);
        return;
    }

    bool wake, stopped;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        stopped = g_stop;
        if (g_pending.size() + size_t(n) > kMaxPending || g_written + uint64_t(n) > kSessionCap) {
            if (!g_capped && g_written + uint64_t(n) > kSessionCap) {
                g_capped = true;
                char note[160];
                int k = std::snprintf(note, sizeof(note),
                                      "[%9.3f] log reached %llu MB this session; only errors are written from here\n", t,
                                      (unsigned long long)(kSessionCap >> 20));
                if (k > 0) g_pending.append(note, size_t(k));
            }
            g_dropped++;
            return;
        }
        if (g_dropped && !g_capped) {
            char note[128];
            int k = std::snprintf(note, sizeof(note), "[%9.3f] (%llu log lines dropped: the log writer was behind)\n", t,
                                  (unsigned long long)g_dropped);
            if (k > 0) g_pending.append(note, size_t(k));
            g_dropped = 0;
        }
        wake = g_pending.empty();
        g_pending.append(line, size_t(n));
        g_written += uint64_t(n);
        if (!stopped) StartWriterLocked();
    }
    if (stopped) Flush();  // the writer has gone (the process is exiting): written straight away
    else if (wake) g_wake.notify_one();
}

void Flush() {
    // a fault in the writer itself must not hang the crash handler: it waits a moment, then flushes what it can
    std::unique_lock<std::timed_mutex> io(g_io, std::chrono::milliseconds(500));
    std::string chunk;
    if (io.owns_lock()) DrainLocked(chunk);
    if (g_file) std::fflush(g_file);
    if (g_mirror) std::fflush(stderr);
}

}  // namespace logx
