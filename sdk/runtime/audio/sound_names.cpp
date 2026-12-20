#include "audio/sound_names.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "core/log.h"

#include <filesystem>
#include <fstream>

namespace audio::names {

namespace {

struct Member {
    uint64_t start = 0;      // file position of its data
    uint32_t size = 0;
    uint32_t local = 0;      // its local header, read once on first use
    int key = -1;
    int32_t samples = -1;    // offset of the "data" chunk's contents in the member, -1 not read yet
    uint32_t byte_rate = 0;
    bool resolved = false;   // start and samples known
};

struct Archive {
    bool ok = false;
    std::vector<Member> members;  // by local header position
};

struct Region {
    uint32_t guest, len;
    int key;
    int64_t offset;  // into the sample data at guest
    uint32_t byte_rate;
};

std::mutex g_lock;
std::unordered_map<std::string, std::unique_ptr<Archive>> g_archives;  // by upper case path
std::vector<std::string> g_keys;
std::unordered_map<std::string, int> g_key_ids;
std::deque<Region> g_regions;  // newest first
constexpr size_t kRegions = 1024;
std::string g_language;
uint64_t g_reads = 0, g_lookups = 0, g_hits = 0, g_content_hits = 0;

// the content index: every dialogue sound's samples, a 32 byte block every kStride bytes, by hash, to its key and
// block number (key << 32 | block). Built by a thread of its own from the dialogue archives as the title opens them,
// so it does not depend on which reads the title makes: it copies its dialogue into the memory it plays from in ways
// the file hooks do not all see. A sorted table, about 8 MB for a language's 256 MB of dialogue
constexpr size_t kBlock = 32, kStride = 512;
struct Block {
    uint64_t hash, value;
    bool operator<(const Block& o) const { return hash < o.hash || (hash == o.hash && value < o.value); }
};
std::vector<Block> g_table;
// a bit per hash (its low 22 bits): a position of the played bytes whose bit is clear is no sound's block, known
// without a search of the table. 512 KB
constexpr size_t kFilterBits = size_t(1) << 22;
std::vector<uint64_t> g_filter(kFilterBits / 64);
inline bool MayHave(uint64_t hash) { return (g_filter[(hash >> 6) & (kFilterBits / 64 - 1)] >> (hash & 63)) & 1; }
inline void Mark(uint64_t hash) { g_filter[(hash >> 6) & (kFilterBits / 64 - 1)] |= uint64_t(1) << (hash & 63); }
// LookupBytes' answers by the bytes' fingerprint: a buffer played again (a gun, an engine loop) is not searched again
struct Answer {
    bool found;
    Hit hit;
};
std::unordered_map<uint64_t, Answer> g_answers;
std::unordered_map<int, uint32_t> g_key_rate;
// each sound by its first bytes (up to kHead of them, and how many): a buffer the title plays from the start is
// named at once, however short (a 360-byte menu click has no two blocks for the content index). -2: two sounds
constexpr size_t kHead = 256;
std::unordered_map<uint64_t, int> g_heads;
uint64_t HeadHash(const uint8_t* p, size_t n) {
    const size_t m = std::min(n, kHead);
    uint64_t h = 1469598103934665603ull ^ (uint64_t(m) << 40);
    for (size_t i = 0; i < m; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
size_t g_indexed = 0;
std::map<std::string, uint64_t> g_unnamed;

struct IndexJob {
    std::string path;
    uint64_t size = 0;
    bool bundle = false;          // a level or menu bundle (.bin): its sounds are named RIFF files within it
    std::vector<Member> members;  // local header and size and key; the rest is read by the indexer
    Reader read;                  // its own, safe on the indexer's thread
};
std::deque<IndexJob> g_jobs;
std::set<std::string> g_queued;  // archive file names, upper case: a copy on another drive is the same sounds
std::condition_variable g_wake;
std::thread g_indexer;
std::atomic<bool> g_stop{false};
struct IndexerStop {
    ~IndexerStop() {
        {
            std::lock_guard<std::mutex> lock(g_lock);
            g_stop = true;
        }
        g_wake.notify_all();
        if (g_indexer.joinable()) g_indexer.join();
    }
} g_indexer_stop;

uint64_t BlockHash(const uint8_t* p) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < kBlock; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
bool Flat(const uint8_t* p) {  // all one byte: no use telling sounds apart
    for (size_t i = 1; i < kBlock; i++)
        if (p[i] != p[0]) return false;
    return true;
}
// the one sound block with this hash; false for none, or for more than one (silence, a sound used twice)
bool Find(uint64_t hash, uint64_t& value) {
    auto it = std::lower_bound(g_table.begin(), g_table.end(), Block{hash, 0});
    if (it == g_table.end() || it->hash != hash) return false;
    value = it->value;
    for (++it; it != g_table.end() && it->hash == hash; ++it)
        if (it->value != value) return false;
    return true;
}

uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24); }

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(uint8_t(c)));
    return s;
}

int Intern(const std::string& name) {
    std::string leaf = name.substr(name.find_last_of("/\\") + 1);
    std::string k = Lower(leaf);
    if (k.size() > 4 && k.compare(k.size() - 4, 4, ".wav") == 0) k.resize(k.size() - 4);
    for (const char* suffix : {"_de", "_fr", "_it", "_es", "_ko", "_tw", "_jp"}) {
        size_t n = std::strlen(suffix);
        if (k.size() > n && k.compare(k.size() - n, n, suffix) == 0) {
            k.resize(k.size() - n);
            break;
        }
    }
    auto it = g_key_ids.find(k);
    if (it != g_key_ids.end()) return it->second;
    int id = int(g_keys.size());
    g_keys.push_back(k);
    g_key_ids.emplace(k, id);
    return id;
}

// the central directory: each stored .wav member's local header
bool Index(Archive& a, uint64_t size, const Reader& read) {
    uint8_t probe[8];
    if (read(0, probe, 4) != 4 || U32(probe) != 0x04034B50) return false;
    // the end record is in the last 64 KB + 22 bytes; find its signature from the end
    std::vector<uint8_t> tail(65558);
    uint64_t tail_at = size > tail.size() ? size - tail.size() : 0;
    size_t got = read(tail_at, tail.data(), size_t(size - tail_at));
    if (got < 22) return false;
    int64_t end = -1;
    for (int64_t i = int64_t(got) - 22; i >= 0; i--) {
        if (U32(&tail[size_t(i)]) == 0x06054B50) {
            end = i;
            break;
        }
    }
    if (end < 0) return false;
    const uint8_t* e = &tail[size_t(end)];
    uint32_t count = U16(e + 10), dir_size = U32(e + 12), dir_at = U32(e + 16);
    std::vector<uint8_t> dir(dir_size);
    if (read(dir_at, dir.data(), dir_size) != dir_size) return false;
    size_t p = 0;
    for (uint32_t i = 0; i < count && p + 46 <= dir.size(); i++) {
        const uint8_t* c = &dir[p];
        if (U32(c) != 0x02014B50) break;
        uint16_t method = U16(c + 10), name_len = U16(c + 28), extra = U16(c + 30), comment = U16(c + 32);
        uint32_t csize = U32(c + 20), local = U32(c + 42);
        if (p + 46 + name_len > dir.size()) break;
        std::string name(reinterpret_cast<const char*>(c + 46), name_len);
        p += 46 + size_t(name_len) + extra + comment;
        std::string lname = Lower(name);
        if (method != 0 || lname.size() < 4 || lname.compare(lname.size() - 4, 4, ".wav") != 0) continue;
        Member m;
        m.local = local;
        m.size = csize;
        m.key = Intern(name);
        a.members.push_back(m);
    }
    std::sort(a.members.begin(), a.members.end(), [](const Member& x, const Member& y) { return x.local < y.local; });
    return !a.members.empty();
}

// the member's data position and its WAV "data" chunk
void Resolve(Member& m, const Reader& read) {
    if (m.resolved) return;
    m.resolved = true;
    uint8_t h[30];
    if (read(m.local, h, 30) != 30 || U32(h) != 0x04034B50) return;
    m.start = uint64_t(m.local) + 30 + U16(h + 26) + U16(h + 28);
    uint8_t w[512];
    size_t n = read(m.start, w, std::min<size_t>(sizeof(w), m.size));
    if (n < 12 || std::memcmp(w, "RIFF", 4) != 0 || std::memcmp(w + 8, "WAVE", 4) != 0) return;
    for (size_t at = 12; at + 8 <= n;) {
        uint32_t len = U32(w + at + 4);
        if (std::memcmp(w + at, "fmt ", 4) == 0 && at + 16 <= n) m.byte_rate = U32(w + at + 16);
        if (std::memcmp(w + at, "data", 4) == 0) {
            m.samples = int32_t(at + 8);
            return;
        }
        at += 8 + len + (len & 1);
    }
}

// one sound's samples into blocks (key << 32 | block number)
void AddBlocks(std::vector<Block>& blocks, int key, const uint8_t* s, size_t got) {
    for (size_t at = 0; at + kBlock <= got; at += kStride)
        if (!Flat(&s[at])) blocks.push_back({BlockHash(&s[at]), uint64_t(uint32_t(key)) << 32 | uint32_t(at / kStride)});
}

// a RIFF WAVE file's byte rate and where its "data" chunk's contents start (-1: none)
int64_t WaveData(const uint8_t* w, size_t n, uint32_t& rate) {
    if (n < 12 || std::memcmp(w, "RIFF", 4) != 0 || std::memcmp(w + 8, "WAVE", 4) != 0) return -1;
    for (size_t at = 12; at + 8 <= n;) {
        uint32_t len = U32(w + at + 4);
        if (std::memcmp(w + at, "fmt ", 4) == 0 && at + 20 <= n) rate = U32(w + at + 16);
        if (std::memcmp(w + at, "data", 4) == 0) return int64_t(at + 8);
        at += 8 + size_t(len) + (len & 1);
    }
    return -1;
}

// the index of an archive saved beside the exe (cache\sound-index), so the next start (each level is a process of
// its own) reads a few MB instead of the archive's hundreds. Keyed by the archive's name, size and contents list
std::filesystem::path CachePath(const IndexJob& job) {
    uint64_t sig = 1469598103934665603ull ^ job.size ^ (job.bundle ? 0x6275 : 0);
    for (const Member& m : job.members) sig = (sig ^ (uint64_t(m.local) << 32 | m.size)) * 1099511628211ull;
    std::string leaf = Lower(job.path.substr(job.path.find_last_of("/\\:") + 1));
    char name[64];
    std::snprintf(name, sizeof name, ".%llx.%016llx.v2.idx", (unsigned long long)job.size, (unsigned long long)sig);
    return app::ExeDir() / "cache" / "sound-index" / (leaf + name);
}

struct Indexed {
    std::vector<std::string> names;                  // the keys, by their number in values
    std::vector<std::pair<uint32_t, uint32_t>> rates;  // name number, byte rate
    std::vector<Block> blocks;                       // value: name number << 32 | block
    std::vector<std::pair<uint64_t, uint32_t>> heads;  // HeadHash of the sound's start, name number
};

bool LoadIndex(const std::filesystem::path& path, Indexed& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    char magic[8];
    uint32_t names = 0, rates = 0;
    uint64_t blocks = 0;
    if (!f.read(magic, 8) || std::memcmp(magic, "RSSNDIX2", 8) != 0 || !f.read(reinterpret_cast<char*>(&names), 4) ||
        names > 1000000)
        return false;
    out.names.resize(names);
    for (auto& n : out.names) {
        uint16_t len = 0;
        if (!f.read(reinterpret_cast<char*>(&len), 2)) return false;
        n.resize(len);
        if (!f.read(n.data(), len)) return false;
    }
    if (!f.read(reinterpret_cast<char*>(&rates), 4) || rates > names) return false;
    out.rates.resize(rates);
    if (!f.read(reinterpret_cast<char*>(out.rates.data()), std::streamsize(rates * sizeof(out.rates[0])))) return false;
    if (!f.read(reinterpret_cast<char*>(&blocks), 8) || blocks > (uint64_t(1) << 28)) return false;
    out.blocks.resize(size_t(blocks));
    if (!f.read(reinterpret_cast<char*>(out.blocks.data()), std::streamsize(blocks * sizeof(Block)))) return false;
    uint32_t heads = 0;
    if (!f.read(reinterpret_cast<char*>(&heads), 4) || heads > 1000000) return false;
    out.heads.resize(heads);
    return bool(f.read(reinterpret_cast<char*>(out.heads.data()), std::streamsize(heads * sizeof(out.heads[0]))));
}

void SaveIndex(const std::filesystem::path& path, const Indexed& in) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    auto part = path;
    part += ".part";
    {
        std::ofstream f(part, std::ios::binary | std::ios::trunc);
        if (!f) return;
        uint32_t names = uint32_t(in.names.size()), rates = uint32_t(in.rates.size());
        uint64_t blocks = in.blocks.size();
        f.write("RSSNDIX2", 8).write(reinterpret_cast<const char*>(&names), 4);
        for (const auto& n : in.names) {
            uint16_t len = uint16_t(std::min<size_t>(n.size(), 65535));
            f.write(reinterpret_cast<const char*>(&len), 2).write(n.data(), len);
        }
        f.write(reinterpret_cast<const char*>(&rates), 4)
            .write(reinterpret_cast<const char*>(in.rates.data()), std::streamsize(rates * sizeof(in.rates[0])));
        f.write(reinterpret_cast<const char*>(&blocks), 8)
            .write(reinterpret_cast<const char*>(in.blocks.data()), std::streamsize(blocks * sizeof(Block)));
        uint32_t heads = uint32_t(in.heads.size());
        f.write(reinterpret_cast<const char*>(&heads), 4)
            .write(reinterpret_cast<const char*>(in.heads.data()), std::streamsize(heads * sizeof(in.heads[0])));
        if (!f) return;
    }
    std::filesystem::rename(part, path, ec);
}

// an archive's sounds, read from it (the indexer's thread)
void ScanArchive(IndexJob& job, Indexed& out, std::unordered_map<int, uint32_t>& local) {
    std::vector<uint8_t> s;
    auto number = [&](int key) {
        auto [it, fresh] = local.emplace(key, uint32_t(local.size()));
        if (fresh) {
            std::lock_guard<std::mutex> lock(g_lock);
            out.names.push_back(key >= 0 && size_t(key) < g_keys.size() ? g_keys[size_t(key)] : std::string());
        }
        return it->second;
    };
    for (const Member& m : job.members) {
        if (g_stop) return;
        uint8_t h[30];
        if (job.read(m.local, h, 30) != 30 || U32(h) != 0x04034B50) continue;
        uint64_t start = uint64_t(m.local) + 30 + U16(h + 26) + U16(h + 28);
        uint8_t w[512];
        size_t n = job.read(start, w, std::min<size_t>(sizeof(w), m.size));
        uint32_t rate = 0;
        int64_t samples = WaveData(w, n, rate);
        if (samples < 0 || uint64_t(samples) >= m.size) continue;
        s.resize(m.size - size_t(samples));
        size_t got = job.read(start + uint64_t(samples), s.data(), s.size());
        uint32_t id = number(m.key);
        AddBlocks(out.blocks, int(id), s.data(), got);
        if (got) out.heads.push_back({HeadHash(s.data(), got), id});
        out.rates.push_back({id, rate});
    }
}

// a bundle's sounds: each a named RIFF WAVE file in it ("<u32 6><u32 length>Name.wav\0<the wave's format>...RIFF")
void ScanBundle(IndexJob& job, Indexed& out) {
    std::vector<uint8_t> d;
    constexpr size_t kChunk = 4u << 20;
    for (uint64_t at = 0;;) {
        if (g_stop) return;
        size_t old = d.size();
        d.resize(old + kChunk);
        size_t got = job.read(at, d.data() + old, kChunk);
        d.resize(old + got);
        at += got;
        if (got < kChunk || d.size() > (512u << 20)) break;
    }
    std::unordered_map<std::string, uint32_t> local;
    for (size_t p = 0; p + 12 <= d.size(); p++) {
        if (d[p] != 'R' || std::memcmp(&d[p], "RIFF", 4) != 0 || std::memcmp(&d[p + 8], "WAVE", 4) != 0) continue;
        // the entry's name: the last "*.wav\0" in the 160 bytes before the file
        std::string name;
        for (size_t q = p; q > 5 && q + 160 > p; q--) {
            if (d[q - 1] == 0 && (d[q - 2] | 0x20) == 'v' && (d[q - 3] | 0x20) == 'a' && (d[q - 4] | 0x20) == 'w' &&
                d[q - 5] == '.') {
                size_t b = q - 5;
                while (b > 0 && (std::isalnum(d[b - 1]) || d[b - 1] == '_' || d[b - 1] == '-' || d[b - 1] == '!')) b--;
                name.assign(reinterpret_cast<const char*>(&d[b]), q - 1 - b);
                break;
            }
        }
        uint32_t riff = U32(&d[p + 4]);
        size_t end = std::min(d.size(), p + 8 + size_t(riff));
        uint32_t rate = 0;
        int64_t samples = WaveData(&d[p], std::min<size_t>(end - p, 512), rate);
        if (name.size() < 5 || samples < 0 || p + size_t(samples) >= end) continue;
        size_t len = end - p - size_t(samples);
        // the same sound in two bundles (every level has them) makes the same blocks: the table holds both, alike
        auto [it, fresh] = local.emplace(name, uint32_t(out.names.size()));
        if (fresh) {
            std::lock_guard<std::mutex> lock(g_lock);
            out.names.push_back(g_keys[size_t(Intern(name))]);
        }
        AddBlocks(out.blocks, int(it->second), &d[p + size_t(samples)], len);
        out.heads.push_back({HeadHash(&d[p + size_t(samples)], len), it->second});
        out.rates.push_back({it->second, rate});
        p = end - 1;
    }
}

// one archive's or bundle's sounds into the content index, on the indexer's thread: from the cache when it has
// them, else read and then saved there
void IndexArchive(IndexJob& job) {
    Indexed found;
    const auto cache = CachePath(job);
    bool cached = LoadIndex(cache, found);
    if (!cached) {
        std::unordered_map<int, uint32_t> local;
        if (job.bundle) ScanBundle(job, found);
        else ScanArchive(job, found, local);
        if (g_stop) return;
        std::sort(found.blocks.begin(), found.blocks.end());
        SaveIndex(cache, found);
    }
    std::lock_guard<std::mutex> lock(g_lock);
    // the cache's name numbers to this process's keys
    std::vector<uint32_t> ids(found.names.size());
    for (size_t i = 0; i < ids.size(); i++) ids[i] = uint32_t(Intern(found.names[i]));
    size_t mid = g_table.size();
    g_table.reserve(mid + found.blocks.size());
    for (const Block& b : found.blocks) {
        uint32_t id = uint32_t(b.value >> 32);
        if (id >= ids.size()) continue;
        g_table.push_back({b.hash, uint64_t(ids[id]) << 32 | (b.value & 0xFFFFFFFFu)});
        Mark(b.hash);
    }
    // the remap keeps each archive's blocks sorted by hash (the hash is the first key)
    std::sort(g_table.begin() + std::ptrdiff_t(mid), g_table.end());
    std::inplace_merge(g_table.begin(), g_table.begin() + std::ptrdiff_t(mid), g_table.end());
    for (auto& [id, rate] : found.rates)
        if (id < ids.size()) g_key_rate[int(ids[id])] = rate;
    for (auto& [hash, id] : found.heads) {
        if (id >= ids.size()) continue;
        auto [it, fresh] = g_heads.emplace(hash, int(ids[id]));
        if (!fresh && it->second != int(ids[id])) it->second = -2;
    }
    g_indexed += found.rates.size();
    g_answers.clear();  // what was not found may be now
    LOGR("subtitles: %s indexed%s, %zu sounds, %zu blocks (%zu in all)", job.path.c_str(), cached ? " (cached)" : "",
         found.rates.size(), found.blocks.size(), g_table.size());
}

void IndexerMain() {
    for (;;) {
        IndexJob job;
        {
            std::unique_lock<std::mutex> lock(g_lock);
            g_wake.wait(lock, [] { return g_stop || !g_jobs.empty(); });
            if (g_stop) return;
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        IndexArchive(job);
    }
}

// a dialogue archive's sounds to the indexer, once per archive name
void QueueIndex(const std::string& up, const Archive* a, uint64_t size, const Opener& open) {
    std::string leaf = up.substr(up.find_last_of("/\\:") + 1);
    if (!open || !g_queued.insert(leaf).second) return;
    IndexJob job;
    job.read = open();
    if (!job.read) return;
    job.path = up;
    job.size = size;
    job.bundle = !a;
    if (a) job.members = a->members;
    g_jobs.push_back(std::move(job));
    if (!g_indexer.joinable()) g_indexer = std::thread(IndexerMain);
    g_wake.notify_one();
}

}  // namespace

void OnRead(const std::string& path, uint64_t size, uint64_t pos, uint32_t guest, uint32_t n, const Reader& read,
            const Opener& open) {
    if (!n || path.size() < 4) return;
    std::string up = path;
    for (char& c : up) c = char(std::toupper(uint8_t(c)));
    if (up.compare(up.size() - 4, 4, ".ZIP") != 0) return;
    if (up.find("_SOUND") == std::string::npos && up.find("SOUND_") == std::string::npos) return;
    std::lock_guard<std::mutex> lock(g_lock);
    if (up.find("DIALOG_SOUND") != std::string::npos)
        g_language = up.find("_DE.ZIP") != std::string::npos ? "de" : up.find("_FR.ZIP") != std::string::npos ? "fr" : "en";
    auto& slot = g_archives[up];
    if (!slot) {
        slot = std::make_unique<Archive>();
        slot->ok = Index(*slot, size, read);
        LOGR("subtitles: sound archive %s, %zu sounds%s", path.c_str(), slot->members.size(), slot->ok ? "" : " (not read)");
        // every sound archive by content: dialogue, effects, music, ambience, cinematics, the interface
        if (slot->ok) QueueIndex(up, slot.get(), size, open);
    }
    Archive& a = *slot;
    if (!a.ok) return;
    // the member whose local header is at or before the read, then the ones after it it reaches
    auto it = std::upper_bound(a.members.begin(), a.members.end(), pos,
                               [](uint64_t p, const Member& m) { return p < m.local; });
    if (it != a.members.begin()) --it;
    uint64_t end = pos + n;
    for (; it != a.members.end() && it->local < end; ++it) {
        Member& m = *it;
        Resolve(m, read);
        if (!m.start || m.samples < 0) continue;
        uint64_t m_end = m.start + m.size;
        uint64_t from = std::max(pos, m.start), to = std::min(end, m_end);
        if (from >= to) continue;
        g_reads++;
        Region r;
        r.guest = guest + uint32_t(from - pos);
        r.len = uint32_t(to - from);
        r.key = m.key;
        r.offset = int64_t(from - m.start) - m.samples;
        r.byte_rate = m.byte_rate;
        // a newer read of the same memory replaces older ones
        g_regions.erase(std::remove_if(g_regions.begin(), g_regions.end(),
                                       [&](const Region& o) { return o.guest >= r.guest && o.guest + o.len <= r.guest + r.len; }),
                        g_regions.end());
        g_regions.push_front(r);
        if (g_regions.size() > kRegions) g_regions.pop_back();
    }
}

void OnBundle(const std::string& path, uint64_t size, const Opener& open) {
    if (path.size() < 4) return;
    std::string up = path;
    for (char& c : up) c = char(std::toupper(uint8_t(c)));
    if (up.compare(up.size() - 4, 4, ".BIN") != 0) return;
    std::lock_guard<std::mutex> lock(g_lock);
    QueueIndex(up, nullptr, size, open);
}

bool Lookup(uint32_t guest, Hit& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_lookups++;
    for (const Region& r : g_regions) {
        if (guest >= r.guest && guest - r.guest < r.len) {
            g_hits++;
            out.key = r.key;
            out.offset = r.offset + int64_t(guest - r.guest);
            out.byte_rate = r.byte_rate;
            return true;
        }
    }
    return false;
}

bool LookupHead(const uint8_t* p, size_t n, Hit& out) {
    if (!p || n < 16) return false;
    const uint64_t h = HeadHash(p, n);
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_heads.find(h);
    if (it == g_heads.end() || it->second < 0) return false;
    out.key = it->second;
    out.offset = 0;
    auto r = g_key_rate.find(it->second);
    out.byte_rate = r == g_key_rate.end() ? 0 : r->second;
    g_content_hits++;
    return true;
}

bool LookupBytes(const uint8_t* p, size_t n, Hit& out) {
    if (!p || n < kStride + kBlock) return false;
    n = std::min<size_t>(n, 16384);  // the first 16 KB: past any silence at the start
    // the bytes' fingerprint: their length and three spans of them
    uint64_t print = 1469598103934665603ull ^ n;
    for (size_t at : {size_t(0), n / 2 - 64, n - 128})
        for (size_t i = 0; i < 128; i++) print = (print ^ p[at + i]) * 1099511628211ull;
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_table.empty()) return false;
    if (auto it = g_answers.find(print); it != g_answers.end()) {
        if (it->second.found) {
            out = it->second.hit;
            g_content_hits++;
        }
        return it->second.found;
    }
    if (g_answers.size() > 8192) g_answers.clear();
    // every byte position of the played bytes against the sounds' blocks; the block a stride on must agree (the
    // same sound, the next block). The filter turns away nearly every position without a search
    for (size_t at = 0; at + kStride + kBlock <= n; at++) {
        uint64_t first = BlockHash(p + at);
        if (!MayHave(first) || Flat(p + at)) continue;
        uint64_t v, next;
        uint64_t second = BlockHash(p + at + kStride);
        if (!MayHave(second) || !Find(first, v) || !Find(second, next) || next != v + 1) continue;
        int key = int(v >> 32);
        out.key = key;
        out.offset = int64_t(v & 0xFFFFFFFFu) * int64_t(kStride) - int64_t(at);
        auto r = g_key_rate.find(key);
        out.byte_rate = r == g_key_rate.end() ? 0 : r->second;
        g_content_hits++;
        g_answers[print] = {true, out};
        return true;
    }
    g_answers[print] = {false, {}};
    return false;
}

void NoteUnnamed(const std::string& what) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_unnamed.size() < 32 || g_unnamed.count(what)) g_unnamed[what]++;
}

Stats TakeStats() {
    std::lock_guard<std::mutex> lock(g_lock);
    Stats s;
    for (auto& [path, a] : g_archives) {
        s.archives++;
        if (!a->ok) s.unreadable++;
    }
    s.reads = g_reads;
    s.lookups = g_lookups;
    s.hits = g_hits;
    s.content_hits = g_content_hits;
    s.indexed = g_indexed;
    std::vector<std::pair<uint64_t, std::string>> u;
    for (auto& [w, n] : g_unnamed) u.push_back({n, w});
    std::sort(u.rbegin(), u.rend());
    for (size_t i = 0; i < u.size() && i < 8; i++)
        s.unnamed += (i ? ", " : "") + u[i].second + " x" + std::to_string(u[i].first);
    g_unnamed.clear();
    g_reads = g_lookups = g_hits = g_content_hits = 0;
    return s;
}

std::string VoiceLanguage() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_language;
}

int KeyOf(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_lock);
    return Intern(name);
}

std::string KeyName(int key) {
    std::lock_guard<std::mutex> lock(g_lock);
    return key >= 0 && size_t(key) < g_keys.size() ? g_keys[size_t(key)] : std::string();
}

}  // namespace audio::names
