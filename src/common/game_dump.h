#pragma once
// Dumping the game's files for modding: every texture and every cutscene, as files to look at, edit or upscale.
// No window and no questions: the step prints "progress <0-1> <text>" lines (RecompLauncher's prepare step and our
// own launcher read them), keeps what an earlier run wrote and exits 0 when all is there.
// - CrimsonSkies.exe --dump-game [--game=<path>]: every texture in the game's level bundles as a PNG into
//   textures\dumps\, named with the key the game gives it (sdk gpu/texturedumper.h), so an edited copy dropped into
//   textures\replacement\ is drawn in its place; then each Bink cutscene (bink1, bink2) into movies\dumps\: by
//   dump_video_format its .bik file as it is, or a lossless MP4 (H.264 and ALAC, FFmpeg downloaded once into tools\,
//   SHA-256 checked). An MP4 put into movies\replacement\ under its name plays in its place, its own sound too
//   (sdk gpu/movies.h). The disc's XMV trailers are not
//   dumped: only its demo launcher plays them, never the game.
// The textures the game makes or loads itself (fonts, menu pictures) are not in the bundles: the in-game dump
// (dump_textures) writes those as they are drawn.
#include <string>

namespace game_dump {

bool Wanted();  // --dump-game or --prepare (RecompLauncher's setup step) on the command line
int Run();      // the step asked for (nothing but a progress line for --prepare alone); the process exit code

bool Done();  // a run wrote everything (textures\dumps\game-dump.txt)

// our launcher's Dump: the step in a child process of this exe, for the game chosen now; Stop ends it (what is
// written so far stays, and the next run carries on)
void Start();
void Stop();
bool Running();
double Progress();      // 0-1 while running
std::string Message();  // the step's last words: what it is doing, or why it stopped
bool Failed();          // it ended without writing all

// what the dump writes, for the launcher: measured in the background (the level files are read once, a few seconds)
// for the game chosen now, and again after a dump; ready false until then
struct Sizes {
    bool ready = false;
    std::string error;                  // the game could not be read
    size_t textures = 0, textures_written = 0;
    uint64_t textures_bytes = 0;        // all the PNGs: those written as they are, the rest estimated
    size_t videos = 0, videos_written = 0;  // in the format chosen now
    uint64_t videos_raw = 0;            // the Bink files: exact
    uint64_t videos_mp4 = 0;            // lossless MP4: estimated from frames, size and length
    double video_seconds = 0;
    uint64_t written_bytes = 0;         // already in textures\dumps and movies\dumps
    uint64_t free_bytes = 0;            // free disk space beside the game
};
Sizes Estimate();  // the latest measurement; starts one when the game or the format changed

}  // namespace game_dump
