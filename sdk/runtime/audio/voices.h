#pragma once
// The sounds playing now, with what the subtitles need: which game sound (audio/sound_names.h), how far into it, and
// where it plays from (DirectSound's 3D voice data). Filled by the DirectSound layer (xdk/dsound.cpp).
#include <cstdint>
#include <vector>

namespace audio {

struct VoiceView {
    int key = -1;            // audio::names::KeyName
    double seconds = 0;      // into the sound
    bool positional = false; // a 3D voice
    bool relative = false;   // position is in listener space (head relative)
    bool has_position = false;
    float position[3] = {};  // DirectSound's (world, or listener space when relative)
    float azimuth = 0, elevation = 0;  // degrees from the listener's front, plus right / up
    float level = 1;         // its distance attenuation, 0 to 1
    bool looping = false;    // a looping buffer (an engine, ambience, a ring the title refills)
};

struct ListenerView {
    float position[3] = {};
    float front[3] = {0, 0, 1};
    float top[3] = {0, 1, 0};
};

// the audible voices whose sound is known
void PlayingVoices(std::vector<VoiceView>& out, ListenerView& listener);

// A movie's own voices (xdk/bink.cpp): those this thread makes while on are the movie's being opened; Claim gives
// them to it (0: none, it did not open) and says how many. While gpu::movies has a replacement's sound for that movie
// they still play, for the movie's timing, but are not heard
void TagMovieVoices(bool on);
uint32_t ClaimMovieVoices(uint32_t bink);

}  // namespace audio
