// BinkGetSummary divides bytes read * 1000 by the read time in ms + 1. Host reads take under a millisecond,
// the time stays 0 and the quotient of a large movie overflows the 32 bit div. Raise the time just enough.
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

#include "app/app.h"
#include "audio/voices.h"
#include "core/log.h"
#include "gpu/movies.h"
#include "xdk/hle.h"

using namespace kernel;

X86_EXTERN_FUNC(GUEST_ORIG(BinkGetSummary));
X86_FUNC(GUEST(BinkGetSummary)) {
    uint32_t bink = R32(ctx.esp + 4);
    if (bink) {
        // 0x134 bytes read, 0x13C read time in ms
        uint64_t scaled = uint64_t(R32(bink + 0x134)) * 1000;
        uint32_t time = R32(bink + 0x13C);
        if (scaled >> 32 > time) W32(bink + 0x13C, uint32_t(scaled >> 32));
    }
    GUEST_ORIG(BinkGetSummary)(ctx, base);
}

// Movies step one frame per game frame, timed by the console's 30 Hz present. Above 30 fps a frame is decoded
// and advanced only once BinkWait, which follows the movie's own rate and audio, says it is due.
namespace {

constexpr hle::Va kBinkWait = SYM(BinkWait);
std::mutex g_held_lock;
std::unordered_set<uint32_t> g_held;  // movies whose frame was not decoded this game frame

}  // namespace

X86_EXTERN_FUNC(GUEST_ORIG(BinkDoFrame));
X86_FUNC(GUEST(BinkDoFrame)) {
    uint32_t bink = R32(ctx.esp + 4);
    if (bink && CallGuest(ctx, kBinkWait, {bink})) {
        std::lock_guard<std::mutex> lock(g_held_lock);
        g_held.insert(bink);
        ctx.eax = 0;
        ctx.esp += 8;
        return;
    }
    GUEST_ORIG(BinkDoFrame)(ctx, base);
}

X86_EXTERN_FUNC(GUEST_ORIG(BinkNextFrame));
X86_FUNC(GUEST(BinkNextFrame)) {
    uint32_t bink = R32(ctx.esp + 4);
    {
        std::lock_guard<std::mutex> lock(g_held_lock);
        if (g_held.erase(bink)) {
            ctx.esp += 8;
            return;
        }
    }
    GUEST_ORIG(BinkNextFrame)(ctx, base);
}

// Upscaled movies (gpu/movies.h): BinkOpen names the movie and gives its struct, BinkClose ends it. Both are found by
// hand in images whose Bink the signatures miss.
#if HAS_BinkOpen && HAS_BinkClose
namespace {

// skip_intro: true once for each of GameInfo::intro_movies, the first time the game opens it. BinkOpen then fails as
// for a missing file, and the game goes on to what follows the movie (Crimson Skies: its player returns at once and
// the next movie or the start menu comes up)
bool SkipIntro(const char* path) {
    if (!app::Get().skip_intro || app::kGame.intro_movies.empty()) return false;
    std::string name(path, strnlen(path, 260));
    size_t slash = name.find_last_of("\\/");
    if (slash != std::string::npos) name.erase(0, slash + 1);
    size_t dot = name.find_last_of('.');
    if (dot != std::string::npos) name.erase(dot);
    for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
    static std::mutex lock;
    static std::unordered_set<std::string> skipped;
    for (const char* intro : app::kGame.intro_movies) {
        if (name != intro) continue;
        std::lock_guard<std::mutex> hold(lock);
        if (!skipped.insert(name).second) return false;  // played as usual after the first time (attract on idle)
        LOGR("movies: %s skipped (skip_intro)", name.c_str());
        return true;
    }
    return false;
}

}  // namespace

X86_EXTERN_FUNC(GUEST_ORIG(BinkOpen));
X86_FUNC(GUEST(BinkOpen)) {
    uint32_t name = R32(ctx.esp + 4), flags = R32(ctx.esp + 8);
    constexpr uint32_t kBinkFileHandle = 0x800000;  // the name is a file handle
    if (name && !(flags & kBinkFileHandle) && SkipIntro(static_cast<const char*>(::kernel::HostPtr(name)))) {
        ctx.eax = 0;
        ctx.esp += 12;  // __stdcall: the return address and both arguments
        return;
    }
    // the sound voices Bink makes while it opens the movie are the movie's: a replacement with its own sound
    // silences them (gpu/movies.h)
    audio::TagMovieVoices(true);
    GUEST_ORIG(BinkOpen)(ctx, base);
    audio::TagMovieVoices(false);
    uint32_t voices = audio::ClaimMovieVoices(ctx.eax);
    if (ctx.eax && name && !(flags & kBinkFileHandle))
        gpu::movies::Opened(ctx.eax, static_cast<const char*>(::kernel::HostPtr(name)), voices);
}

X86_EXTERN_FUNC(GUEST_ORIG(BinkClose));
X86_FUNC(GUEST(BinkClose)) {
    gpu::movies::Closed(R32(ctx.esp + 4));
    GUEST_ORIG(BinkClose)(ctx, base);
}
#endif
