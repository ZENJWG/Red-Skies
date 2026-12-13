#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Replacement movies: movies\replacement\<name>.mp4 beside the exe (replace_movies), the game's own <name>.bik with
// the same length (a frame more or less is let through) at its size or larger in its shape, is drawn in place of the
// Bink frames: at the same frame rate frame for frame, at a higher one (60 fps from frame interpolation) the frames
// between as the time passes, when the game draws more often than the movie moves. The Bink file still plays (its timing and audio); only the picture
// changes. No file, another frame count or shape, or a decode error: the original frames are drawn.
namespace gpu::movies {

// after BinkOpen: the movie's file and its Bink struct (Width +0, Height +4, Frames +8, FrameNum +0xC), and how many
// sound voices it made (xdk/bink.cpp)
void Opened(uint32_t bink, const char* path, uint32_t voices);
// before BinkClose
void Closed(uint32_t bink);

struct Frame {
    uint32_t width = 0, height = 0;
    uint32_t number = 0;  // 1-based, as Bink counts
    std::vector<uint8_t> bgrx;  // rows packed, top down
};

// render thread: is a guest texture of this size the playing movie's frame? Then out gets the upscaled frame for
// the Bink frame now shown when it is decoded and newer than have (0: none yet); true when out was filled
bool IsMovie(uint32_t width, uint32_t height);
bool Take(uint32_t have, Frame& out);  // have and out.number: the file's own frame numbers
// the file's frame number is (near enough) the one for now: else the game's own frame is drawn
bool Current(uint32_t number);
// the Bink frame number now shown
uint32_t Shown();
// the movie playing (its file name without folder or extension, lower case) and how far into it, in seconds, from
// the frame shown and the movie's frame rate; false when none plays
bool Now(std::string& name, double& seconds);

// A replacement's own sound: its audio track, if it has one, is heard in place of the movie's (whose voices play on
// unheard, as the movie's clock). The audio thread: the movie whose voices to silence now, 0 for none; then the
// replacement's sound for the frames to come, added to the mix bins (interleaved, stride floats a frame, front
// left, front right, centre, sub, back left, back right first), following the frame shown
uint32_t SoundReplaced();
void MixSound(float* bins, uint32_t frames, uint32_t stride);

}  // namespace gpu::movies
