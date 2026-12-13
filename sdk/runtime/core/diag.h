#pragma once
#include <vector>
#include <cstdlib>
#include <filesystem>

// diagnostics switched on by environment variables, read once
namespace diag {

// XBE_PERF set: perf log lines once a second and the read-backs named
inline bool Perf() {
    static const bool on = std::getenv("XBE_PERF") != nullptr;
    return on;
}

// XBE_CENSUS set: every 600th frame, what its draws are (gpu: what a ray traced scene would be built from)
inline bool Census() {
    static const bool on = std::getenv("XBE_CENSUS") != nullptr;
    return on;
}

// XBE_SHOT_EVERY=n: a screenshot (as F12) every n presented frames, 0 off
inline unsigned ShotEvery() {
    static const unsigned n = [] {
        const char* v = std::getenv("XBE_SHOT_EVERY");
        return v ? unsigned(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    return n;
}

// XBE_CAPTURE_EVERY=n: a frame capture (as F3, with XBE_CAPTURE_DIR) every n presented frames, 0 off
inline unsigned CaptureEvery() {
    static const unsigned n = [] {
        const char* v = std::getenv("XBE_CAPTURE_EVERY");
        return v ? unsigned(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    return n;
}

// XBE_SKIP_PROGRAMS=hash,hash: vertex programs (16 hex digits, as the census names them) whose draws are skipped,
// to find what a program draws
inline const std::vector<uint64_t>& SkipPrograms() {
    static const std::vector<uint64_t> list = [] {
        std::vector<uint64_t> v;
        const char* e = std::getenv("XBE_SKIP_PROGRAMS");
        while (e && *e) {
            char* end = nullptr;
            uint64_t h = std::strtoull(e, &end, 16);
            if (end == e) break;
            v.push_back(h);
            e = *end ? end + 1 : end;
        }
        return v;
    }();
    return list;
}

// XBE_RT_DEBUG set: ray traced shadows drawn as a tint, red in shadow, blue facing away from the sun
inline bool RtDebug() {
    static const bool on = std::getenv("XBE_RT_DEBUG") != nullptr;
    return on;
}

// XBE_CAPTURE_DIR: where F3 saves a frame, empty: F3 does not capture
inline const std::filesystem::path& CaptureDir() {
    static const std::filesystem::path dir = [] {
        const wchar_t* v = _wgetenv(L"XBE_CAPTURE_DIR");
        return v ? std::filesystem::path(v) : std::filesystem::path();
    }();
    return dir;
}

}  // namespace diag
