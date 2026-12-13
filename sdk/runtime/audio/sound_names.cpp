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

#include "core/log.h"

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
std::unordered_map<int, uint32_t> g_key_rate;
size_t g_indexed = 0;
std::map<std::string, uint64_t> g_unnamed;

struct IndexJob {
    std::string path;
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

// one archive's sounds into the content index, on the indexer's thread
void IndexArchive(IndexJob& job) {
    std::vector<Block> blocks;
    std::vector<std::pair<int, uint32_t>> rates;
    std::vector<uint8_t> s;
    size_t sounds = 0;
    for (const Member& m : job.members) {
        if (g_stop) return;
        uint8_t h[30];
        if (job.read(m.local, h, 30) != 30 || U32(h) != 0x04034B50) continue;
        uint64_t start = uint64_t(m.local) + 30 + U16(h + 26) + U16(h + 28);
        uint8_t w[512];
        size_t n = job.read(start, w, std::min<size_t>(sizeof(w), m.size));
        if (n < 12 || std::memcmp(w, "RIFF", 4) != 0 || std::memcmp(w + 8, "WAVE", 4) != 0) continue;
        int64_t samples = -1;
        uint32_t rate = 0;
        for (size_t at = 12; at + 8 <= n;) {
            uint32_t len = U32(w + at + 4);
            if (std::memcmp(w + at, "fmt ", 4) == 0 && at + 20 <= n) rate = U32(w + at + 16);
            if (std::memcmp(w + at, "data", 4) == 0) {
                samples = int64_t(at + 8);
                break;
            }
            at += 8 + size_t(len) + (len & 1);
        }
        if (samples < 0 || uint64_t(samples) >= m.size) continue;
        s.resize(m.size - size_t(samples));
        size_t got = job.read(start + uint64_t(samples), s.data(), s.size());
        for (size_t at = 0; at + kBlock <= got; at += kStride)
            if (!Flat(&s[at])) blocks.push_back({BlockHash(&s[at]), uint64_t(uint32_t(m.key)) << 32 | uint32_t(at / kStride)});
        rates.push_back({m.key, rate});
        sounds++;
    }
    std::sort(blocks.begin(), blocks.end());
    std::lock_guard<std::mutex> lock(g_lock);
    size_t mid = g_table.size();
    g_table.insert(g_table.end(), blocks.begin(), blocks.end());
    std::inplace_merge(g_table.begin(), g_table.begin() + std::ptrdiff_t(mid), g_table.end());
    for (auto& [key, rate] : rates) g_key_rate[key] = rate;
    g_indexed += sounds;
    LOGR("subtitles: %s indexed, %zu sounds, %zu blocks (%zu in all)", job.path.c_str(), sounds, blocks.size(), g_table.size());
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
void QueueIndex(const std::string& up, const Archive& a, const Opener& open) {
    std::string leaf = up.substr(up.find_last_of("/\\:") + 1);
    if (!open || !g_queued.insert(leaf).second) return;
    IndexJob job;
    job.read = open();
    if (!job.read) return;
    job.path = up;
    job.members = a.members;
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
        if (slot->ok && up.find("DIALOG") != std::string::npos) QueueIndex(up, *slot, open);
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

bool LookupBytes(const uint8_t* p, size_t n, Hit& out) {
    if (!p || n < kStride + kBlock) return false;
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_table.empty()) return false;
    n = std::min<size_t>(n, 16384);  // the first 16 KB: past any silence at the start
    // every byte position of the played bytes against the sounds' blocks; the block a stride on must agree (the
    // same sound, the next block)
    for (size_t at = 0; at + kStride + kBlock <= n; at++) {
        if (Flat(p + at)) continue;
        uint64_t v, next;
        if (!Find(BlockHash(p + at), v) || !Find(BlockHash(p + at + kStride), next) || next != v + 1) continue;
        int key = int(v >> 32);
        out.key = key;
        out.offset = int64_t(v & 0xFFFFFFFFu) * int64_t(kStride) - int64_t(at);
        auto r = g_key_rate.find(key);
        out.byte_rate = r == g_key_rate.end() ? 0 : r->second;
        g_content_hits++;
        return true;
    }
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
