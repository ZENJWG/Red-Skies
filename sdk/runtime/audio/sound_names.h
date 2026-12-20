#pragma once
// Which game sound a block of guest memory holds, for the subtitles.
//
// The title keeps its sounds as stored (uncompressed) members of zip archives on the disc (SH_dialog_sound.zip...).
// Each read of such an archive is matched to its member through the archive's central directory, and the guest memory
// it filled is remembered with the member's name. When DirectSound is then handed that memory (a stream's packet, a
// buffer's data), the voice knows which sound it plays and where in it: Lookup gives the sound's key and the byte
// offset into its PCM / ADPCM data at that address.
//
// A key is the member's file name, lower case, without ".wav" and without the language suffix (_de, _fr):
// ca/res/sound/streaming/dialog_DE/SeaHaven/SH_Boss_001_BETTY_DE.wav -> sh_boss_001_betty
#include <cstdint>
#include <functional>
#include <string>

namespace audio::names {

// reads at a position of the archive (the count read)
using Reader = std::function<size_t(uint64_t pos, void* out, size_t len)>;

// a reader of the archive of its own (its own file handle), safe on another thread; empty when none can be made
using Opener = std::function<Reader()>;

// a read of n bytes at file position pos into guest memory at guest; path: the title's (Xbox) path of the file, size
// its length.
// Archives with "_sound" or "sound_" in their names only; others return at once. A dialogue archive's sounds are
// indexed by content (for LookupBytes) on a thread of their own the first time it is read, through open's reader
void OnRead(const std::string& path, uint64_t size, uint64_t pos, uint32_t guest, uint32_t n, const Reader& read,
            const Opener& open = {});

// a bundle (.bin: a level's or the menus') the title reads: the sounds it holds (named RIFF files: guns, engines,
// the interface) are indexed by content, like the sound archives'. Once per file name
void OnBundle(const std::string& path, uint64_t size, const Opener& open);

struct Hit {
    int key = -1;            // KeyName(key)
    int64_t offset = 0;      // bytes into the sound's sample data at the address (negative: in its header)
    uint32_t byte_rate = 0;  // the sound's average bytes a second, 0 unknown
};
// the newest read that filled the address; false when none did
bool Lookup(uint32_t guest, Hit& out);
// the sound whose samples these bytes are, by content: for a title that copies a sound out of the memory it read it
// into before playing it. p: n bytes of the guest's memory at the address played; Hit::offset is at p
bool LookupBytes(const uint8_t* p, size_t n, Hit& out);
// a sound played from its start, by its first bytes (any length, even a few hundred bytes)
bool LookupHead(const uint8_t* p, size_t n, Hit& out);
// a playing voice no sound was found for, by its format and kind (for the report)
void NoteUnnamed(const std::string& what);
std::string KeyName(int key);
// the key of a sound by its name (made the same way as an archive member's), for sounds that come from elsewhere:
// a movie's voice track is "movie_<movie name>"
int KeyOf(const std::string& name);
// the language of the dialogue the title reads ("en", "de", "fr"), from its archives' names; empty before any
std::string VoiceLanguage();

// for the subtitles' report: sound archives seen (and how many could not be read), and since the last call the reads
// matched to sounds, DirectSound's lookups and how many found a sound
struct Stats {
    int archives = 0, unreadable = 0;
    uint64_t reads = 0, lookups = 0, hits = 0, content_hits = 0;
    size_t indexed = 0;  // sounds whose samples are in the content index
    std::string unnamed;  // the most common formats of voices no sound was found for
};
Stats TakeStats();

}  // namespace audio::names
