#include "gpu/meshpack.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <dxgiformat.h>

#include "app/app.h"
#include "core/log.h"
#include "gpu/vertex.h"

namespace gpu::meshpack {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Vec = std::array<float, 3>;
using Key = uint64_t;
constexpr uint32_t kMaxVertices = 262144, kMaxIndices = 1048576;
constexpr uint64_t kMaxBytes = 32ull << 20;
constexpr size_t kMaxDumps = 4096;
uint64_t upload_serial = 0;

struct Layout {
    int uv = -1, normal = -1;
};

bool Attributes(const Assembled& a, Layout& l) {
    if (!(a.regs & 1) || (a.decode & 15) == kDecodeFloat2H || !a.buffer_count || a.buffer_count > 16) return false;
    for (unsigned b = 0; b < a.buffer_count; ++b) {
        const auto& v = a.buffers[b];
        if (!v.src || !v.stride || uint64_t(a.vertex_count) * v.stride > v.bytes) return false;
    }
    for (int r = 0; r < 16; ++r) {
        if (!(a.regs & (1u << r))) continue;
        auto e = a.elements[r];
        if (e.buffer >= a.buffer_count) return false;
        bool xyz = e.format == DXGI_FORMAT_R32G32B32_FLOAT || e.format == DXGI_FORMAT_R32G32B32A32_FLOAT;
        bool packed = e.format == DXGI_FORMAT_R32_UINT && ((a.decode >> (4 * r)) & 15) == kDecodePacked;
        bool uv = e.format == DXGI_FORMAT_R32G32_FLOAT;
        if (r == 0 && !xyz) return false;
        if (uv && (l.uv < 0 || r == 9)) l.uv = r;
        if (packed && l.normal < 0) l.normal = r;
        if ((r == 1 || r == 2) && e.format == DXGI_FORMAT_R32G32B32_FLOAT && l.normal < 0)
            l.normal = r;
        if (e.offset + (xyz ? 12u : uv ? 8u : packed ? 4u : 0u) > a.buffers[e.buffer].stride) return false;
    }
    return true;
}

const uint8_t* At(const Assembled& a, int reg, uint32_t v) {
    auto e = a.elements[reg];
    const auto& b = a.buffers[e.buffer];
    return b.src + size_t(v) * b.stride + e.offset;
}

Vec Read(const Assembled& a, int reg, uint32_t v) {
    Vec result{};
    auto p = At(a, reg, v);
    auto f = a.elements[reg].format;
    if (f == DXGI_FORMAT_R32_UINT) {
        uint32_t u;
        std::memcpy(&u, p, 4);
        result = {std::max(-1.f, (int32_t(u << 21) >> 21) / 1023.f),
                  std::max(-1.f, (int32_t(u << 10) >> 21) / 1023.f),
                  std::max(-1.f, (int32_t(u) >> 22) / 511.f)};
    } else {
        std::memcpy(result.data(), p, f == DXGI_FORMAT_R32G32_FLOAT ? 8 : 12);
    }
    return result;
}

bool Valid(const Vec& p) {
    for (float x : p)
        if (!std::isfinite(x) || std::abs(x) > 1e8f) return false;
    return true;
}

// Keep the draw's index order (including strip joins), but remove base offsets and unused vertices.
// Never include guest addresses, world transforms, padding, or per-frame lighting in the key.
struct Original {
    std::vector<uint32_t> sequence, source, remap;
    Key key = 0;

    bool Identify(const Assembled& a, const Layout& l, uint32_t n, bool primary_only = false) {
        if (a.index_count && !a.index_src) return false;
        key = 14695981039346656037ull;
        auto mix = [&](uint32_t x) { key = (key ^ x) * 1099511628211ull; };
        const uint16_t regs = primary_only ? 63 : a.regs;
        mix(regs);
        mix(a.strip);
        mix(n);
        mix(a.vertex_count);
        for (int r = 0; r < 16; ++r)
            if (regs & (1u << r)) {
                auto e = a.elements[r];
                mix(e.format | uint32_t(e.buffer) << 8 | uint32_t(e.offset) << 16);
                mix(a.buffers[e.buffer].stride);
                mix((a.decode >> (4 * r)) & 15);
            }
        sequence.resize(n);
        remap.assign(a.vertex_count, UINT32_MAX);
        source.clear();
        for (uint32_t i = 0; i < n; ++i) {
            int64_t v = i;
            if (a.index_count) {
                uint32_t ix = 0;
                unsigned width = a.index16 ? 2 : 4;
                std::memcpy(&ix, static_cast<const uint8_t*>(a.index_src) + size_t(i) * width, width);
                v = int64_t(ix) + a.base_vertex;
            }
            if (v < 0 || v >= a.vertex_count) return false;
            mix(uint32_t(v));
            if (remap[v] == UINT32_MAX) {
                remap[v] = uint32_t(source.size());
                source.push_back(uint32_t(v));
                for (int r : {0, l.uv, l.normal}) {
                    if (r < 0) continue;
                    auto p = At(a, r, uint32_t(v));
                    int words = r == l.uv ? 2 : a.elements[r].format == DXGI_FORMAT_R32_UINT ? 1 : 3;
                    for (int j = 0; j < words; ++j) {
                        uint32_t bits;
                        std::memcpy(&bits, p + 4 * j, 4);
                        mix(bits);
                    }
                }
            }
            sequence[i] = remap[v];
        }
        return source.size() >= 3;
    }
};

struct Dump {
    fs::path path;
    std::vector<Vec> positions, uv, normals;
    std::vector<uint32_t> faces;
    size_t Bytes() const { return positions.size() * 36 + faces.size() * 4; }

    bool Capture(const Assembled& a, const Original& orig, const Layout& l) {
        for (uint32_t i : orig.source) {
            positions.push_back(Read(a, 0, i));
            if (!Valid(positions.back())) return false;
            if (l.uv >= 0) {
                uv.push_back(Read(a, l.uv, i));
                if (!Valid(uv.back())) return false;
            }
            if (l.normal >= 0) {
                normals.push_back(Read(a, l.normal, i));
                if (!Valid(normals.back())) return false;
            }
        }
        const auto& seq = orig.sequence;
        for (size_t i = 0; i + 2 < seq.size(); i += a.strip ? 1 : 3) {
            uint32_t x = seq[i], y = seq[i+1], z = seq[i+2];
            if (x == y || x == z || y == z) continue;
            if (a.strip && (i & 1)) std::swap(x, y);
            faces.insert(faces.end(), {x+1, y+1, z+1});
        }
        return !faces.empty();
    }

    void Write() const {
        std::error_code ec;
        if (fs::exists(path, ec)) return;
        std::ofstream out(path);
        out.imbue(std::locale::classic());
        out << "# Red Skies | local coordinates | keep the filename for replacement\n" << std::setprecision(9);
        for (auto p : positions) out << "v " << p[0] << ' ' << p[1] << ' ' << p[2] << '\n';
        for (auto p : uv) out << "vt " << p[0] << ' ' << 1.0 - p[1] << '\n';
        for (auto p : normals) out << "vn " << p[0] << ' ' << p[1] << ' ' << p[2] << '\n';
        for (size_t k = 0; k < faces.size(); ++k) {
            auto i = faces[k];
            out << (k % 3 ? " " : "f ") << i;
            if (!uv.empty()) out << '/' << i;
            if (!normals.empty()) out << (uv.empty() ? "//" : "/") << i;
            if (k % 3 == 2) out << '\n';
        }
        out.close();
        if (!out) LOGE("mesh dump: could not write %s", path.filename().string().c_str());
    }
};

// Never keep pointers into guest memory on the background writer.
class Writer {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Dump> queue;
    size_t bytes = 0;
    bool stopping = false;
    std::thread thread;

    void Run() {
        std::unique_lock lock(mutex);
        for (;;) {
            ready.wait(lock, [&] { return stopping || !queue.empty(); });
            if (queue.empty()) return;
            auto d = std::move(queue.front());
            queue.pop_front();
            bytes -= d.Bytes();
            lock.unlock();
            d.Write();
            lock.lock();
        }
    }

public:
    bool Push(Dump&& d) {
        std::lock_guard lock(mutex);
        if (bytes + d.Bytes() > (64ull << 20)) return false;
        if (!thread.joinable()) thread = std::thread([this] { Run(); });
        bytes += d.Bytes();
        queue.push_back(std::move(d));
        ready.notify_one();
        return true;
    }
    ~Writer() {
        if (!thread.joinable()) return;
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        ready.notify_one();
        thread.join();
    }
};

// OBJ uses independent indices for positions, UVs and normals. Split corners at seams.
struct Corner {
    int v = -1, t = -1, n = -1;
    auto operator<=>(const Corner&) const = default;
};

bool Index(std::string_view field, size_t count, int& value) {
    int i = 0;
    auto end = field.data() + field.size();
    auto result = std::from_chars(field.data(), end, i);
    if (result.ec != std::errc() || result.ptr != end || !i) return false;
    value = i < 0 ? int(count) + i : i - 1;
    return value >= 0 && size_t(value) < count;
}

struct Obj {
    std::vector<Vec> positions, uv, normals;
    std::vector<Corner> corners;
    std::vector<uint32_t> indices;

    bool ParseCorner(std::string_view s, Corner& c) const {
        auto slash = s.find('/');
        if (!Index(s.substr(0, slash), positions.size(), c.v)) return false;
        if (slash == s.npos) return true;
        s.remove_prefix(slash + 1);
        slash = s.find('/');
        if (slash != 0 && !Index(s.substr(0, slash), uv.size(), c.t)) return false;
        return slash == s.npos || Index(s.substr(slash + 1), normals.size(), c.n);
    }

    bool Load(const fs::path& path) {
        std::error_code ec;
        if (fs::file_size(path, ec) > kMaxBytes || ec) return false;
        std::ifstream in(path);
        std::map<Corner, uint32_t> seen;
        std::string line, op;
        std::istringstream row;
        row.imbue(std::locale::classic());
        while (std::getline(in, line)) {
            if (line.size() > (1u << 20)) return false;
            row.clear();
            row.str(line.substr(0, line.find('#')));
            if (!(row >> op)) continue;
            if (op == "v" || op == "vn" || op == "vt") {
                Vec p{};
                if (!(row >> p[0])) return false;
                if (op == "vt") {
                    double y;
                    if (!(row >> y)) return false;
                    p[1] = float(1.0 - y);
                } else if (!(row >> p[1] >> p[2])) return false;
                auto& data = op == "v" ? positions : op == "vt" ? uv : normals;
                if (!Valid(p) || data.size() >= kMaxVertices) return false;
                data.push_back(p);
            } else if (op == "f") {
                uint32_t first = 0, last = 0, count = 0;
                std::string word;
                while (row >> word) {
                    Corner c;
                    if (!ParseCorner(word, c)) return false;
                    auto [it, added] = seen.try_emplace(c, uint32_t(corners.size()));
                    if (added) {
                        if (corners.size() >= kMaxVertices) return false;
                        corners.push_back(c);
                    }
                    auto i = it->second;
                    if (!count) first = i;
                    if (count >= 2) {
                        if (indices.size() + 3 > kMaxIndices) return false;
                        indices.insert(indices.end(), {first, last, i});
                    }
                    ++count;
                    last = i;
                }
                if (count < 3) return false;
            }
        }
        return in.eof() && !indices.empty();
    }
};

// Transfer attributes that OBJ has no way to express (colours, weights, secondary UVs).
// Match by position index for edits in place. For new topology use the closest source vertex.
struct Nearest {
    struct Point { Vec p; uint32_t index; };
    std::vector<Point> points;

    void Build(size_t lo, size_t hi, int axis = 0) {
        if (hi <= lo + 1) return;
        size_t mid = (lo + hi) / 2;
        std::nth_element(points.begin()+lo, points.begin()+mid, points.begin()+hi,
                         [axis](const Point& a, const Point& b) { return a.p[axis] < b.p[axis]; });
        Build(lo, mid, (axis+1)%3);
        Build(mid+1, hi, (axis+1)%3);
    }

    void Find(const Vec& p, size_t lo, size_t hi, float& distance, uint32_t& best, int axis = 0) const {
        if (lo >= hi) return;
        size_t mid = (lo + hi) / 2;
        const auto& q = points[mid];
        float x = p[0]-q.p[0], y = p[1]-q.p[1], z = p[2]-q.p[2];
        float d = x*x + y*y + z*z;
        if (d < distance) distance = d, best = q.index;
        float delta = p[axis] - q.p[axis];
        int next = (axis+1)%3;
        if (delta < 0) Find(p, lo, mid, distance, best, next);
        else Find(p, mid+1, hi, distance, best, next);
        if (delta*delta < distance) {
            if (delta < 0) Find(p, mid+1, hi, distance, best, next);
            else Find(p, lo, mid, distance, best, next);
        }
    }
};

// Rock formations use the game's 32-byte terrain layout. The last four short2
// channels can differ between instances of the same geometry, so the pack
// stores midpoint parents and reconstructs those channels from the live draw.
struct Terrain {
    struct Vertex {
        Vec position;
        uint32_t normal;
        std::array<int16_t, 8> channels;
    };
    static_assert(sizeof(Vertex) == 32);
    std::vector<Vertex> vertices;
    std::vector<std::array<uint16_t, 2>> parents;
    std::vector<uint16_t> indices;
    // Instances can alternate between two sets of light/UV channels.
    // Retain the previous expansion only once a second variant is seen.
    std::vector<Vertex> previous;
    uint64_t upload_id = 0, previous_id = 0;
    float lo[3] = {1e30f,1e30f,1e30f}, hi[3] = {-1e30f,-1e30f,-1e30f};

    // Player aircraft add v6-v9 (four float3s) or v6-v7 (float3 + float4).
    // Keep the live shader declaration and match the same v0-v5 geometry.
    static bool Auxiliary(const Assembled& a) {
        if (a.buffer_count != 2 || (a.regs != 1023 && a.regs != 255)) return false;
        const bool full = a.regs == 1023;
        const auto stride = a.buffers[1].stride;
        if (full ? stride != 48 : (stride != 28 && stride != 32 && stride != 48)) return false;
        for (int r = 6; r < (full ? 10 : 8); ++r) {
            const auto e = a.elements[r];
            const auto format = !full && r == 7 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32G32B32_FLOAT;
            if (e.buffer != 1 || e.offset != 12*(r-6) || e.format != format) return false;
        }
        return true;
    }

    static bool Compatible(const Assembled& a) {
        if (a.regs != 63 || a.buffer_count != 1) return false;
        return Primary(a);
    }

    static bool Primary(const Assembled& a) {
        for (int r = 0; r < 6; ++r) if (a.elements[r].buffer != 0) return false;
        if (a.buffers[0].stride != 32 ||
            a.elements[0].format != DXGI_FORMAT_R32G32B32_FLOAT || a.elements[0].offset ||
            a.elements[1].format != DXGI_FORMAT_R32_UINT || a.elements[1].offset != 12 ||
            ((a.decode >> 4) & 15) != kDecodePacked) return false;
        for (int r = 2; r < 6; ++r) {
            auto e = a.elements[r];
            if (e.format != DXGI_FORMAT_R16G16_SINT || e.offset != 8 + 4*r) return false;
        }
        return true;
    }

    bool ReadFile(const fs::path& path, uintmax_t bytes, uint32_t offset) {
        // RSM1, original vertex count, total vertex count, triangle list index count.
        std::ifstream in(path, std::ios::binary);
        if (offset && !in.seekg(offset)) return false;
        uint32_t header[4];
        if (!in.read(reinterpret_cast<char*>(header), sizeof(header)) || std::memcmp(header, "RSM1", 4))
            return false;
        const auto base = header[1], nv = header[2], ni = header[3];
        if (base < 3 || nv < base || nv > 65535 ||
            !ni || ni % 3 || ni > kMaxIndices || bytes != 16 + nv*16 + (nv-base)*4 + ni*2) return false;
        std::vector<std::array<uint32_t, 4>> packed(nv);
        parents.resize(nv - base);
        indices.resize(ni);
        if (!in.read(reinterpret_cast<char*>(packed.data()), nv*16) ||
            (nv > base && !in.read(reinterpret_cast<char*>(parents.data()), (nv-base)*4)) ||
            !in.read(reinterpret_cast<char*>(indices.data()), ni*2)) return false;
        for (size_t i = 0; i < parents.size(); ++i)
            if (parents[i][0] >= base+i || parents[i][1] >= base+i) return false;
        for (auto i : indices)
            if (i >= nv) return false;
        vertices.resize(nv);
        for (size_t i = 0; i < nv; ++i) {
            std::memcpy(vertices[i].position.data(), packed[i].data(), 12);
            if (!Valid(vertices[i].position)) return false;
            vertices[i].normal = packed[i][3];
            for (int c=0;c<3;++c) { lo[c]=std::min(lo[c],vertices[i].position[c]); hi[c]=std::max(hi[c],vertices[i].position[c]); }
        }
        return true;
    }

    bool Load(const fs::path& path, uintmax_t bytes, const Assembled& a, uint32_t offset) {
        if (!Compatible(a) && !(Auxiliary(a) && Primary(a))) return false;
        if (vertices.empty() && !ReadFile(path, bytes, offset)) return false;
        return vertices.size() >= parents.size() && vertices.size() - parents.size() == a.vertex_count;
    }

    void Bind(Assembled& a, const std::array<int16_t,8>* channels = nullptr) {
        const uint32_t base = uint32_t(vertices.size() - parents.size());
        auto source = [&](uint32_t i) -> const void* {
            if (channels) return channels[i].data();
            return a.buffers[0].src + 32*i + 16;
        };
        auto matches = [&](const std::vector<Vertex>& v) {
            for (uint32_t i = 0; i < base; ++i)
                if (std::memcmp(v[i].channels.data(), source(i), 16)) return false;
            return true;
        };
        bool changed = !upload_id || !matches(vertices);
        if (changed && upload_id && app::Get().mesh_gpu_cache) {
            // Geometry is immutable for this replacement. Swap the complete
            // buffer and its GPU identity together, including midpoint data.
            if (previous.empty()) previous = vertices;
            previous.swap(vertices);
            std::swap(previous_id, upload_id);
            changed = !upload_id || !matches(vertices);
        }
        if (changed) {
            for (uint32_t i = 0; i < base; ++i)
                std::memcpy(vertices[i].channels.data(), source(i), 16);
            for (size_t i = 0; i < parents.size(); ++i) {
                auto [a0, a1] = parents[i];
                auto& out = vertices[base+i].channels;
                for (size_t k = 0; k < out.size(); ++k)
                    out[k] = int16_t((int(vertices[a0].channels[k]) + vertices[a1].channels[k]) / 2);
            }
            upload_id = ++upload_serial;
        }
        if (a.buffer_count == 2) {
            // Interpolate the live per-vertex shading data using the same
            // parent chain as UVs. Never reuse a previous draw's light data.
            static thread_local std::vector<float> extra;
            auto& stream = a.buffers[1];
            const size_t width = stream.stride / sizeof(float);
            extra.resize(vertices.size()*width);
            std::memcpy(extra.data(), stream.src, size_t(base)*stream.stride);
            for (size_t i = 0; i < parents.size(); ++i) {
                const auto [left, right] = parents[i];
                for (size_t k = 0; k < width; ++k)
                    extra[(base+i)*width+k] = .5f*extra[left*width+k] + .5f*extra[right*width+k];
            }
            stream.src = reinterpret_cast<const uint8_t*>(extra.data());
            stream.bytes = uint32_t(extra.size()*sizeof(float));
        }
        a.mesh_upload_id = upload_id;
        a.mesh_terrain = true;
        a.vertex_count = uint32_t(vertices.size());
        a.buffers[0] = {reinterpret_cast<const uint8_t*>(vertices.data()), a.vertex_count*32, 32};
        a.strip = false;
        a.index16 = true;
        a.base_vertex = 0;
        a.draw_count = 0;
        a.index_src = indices.data();
        a.index_count = uint32_t(indices.size());
    }
};

struct Replacement {
    fs::path path;
    fs::file_time_type time{};
    uintmax_t bytes = 0;
    bool is_terrain = false;
    uint32_t offset = 0;
    Terrain terrain;
    bool tried = false;
    uint64_t revision = 0;
    Obj obj;
    std::vector<uint32_t> source;

    bool Prepare(const Original& orig, const Assembled& a) {
        if (is_terrain) return terrain.Load(path, bytes, a, offset);
        expanded = {};
        source_max = -1;
        indices16.clear();
        if (!obj.Load(path)) return false;
        uint64_t stride = 0;
        for (unsigned i = 0; i < a.buffer_count; ++i) stride += a.buffers[i].stride;
        if (obj.corners.size() * stride > kMaxBytes) return false;
        if (obj.positions.size() == orig.source.size()) {
            source = orig.source;
        } else {
            Nearest tree;
            for (auto i : orig.source) {
                auto p = Read(a, 0, i);
                if (!Valid(p)) return false;
                tree.points.push_back({p, i});
            }
            tree.Build(0, tree.points.size());
            source.resize(obj.positions.size());
            for (size_t i = 0; i < source.size(); ++i) {
                float distance = 1e30f;
                tree.Find(obj.positions[i], 0, tree.points.size(), distance, source[i]);
            }
        }
        return true;
    }

    void Bind(Assembled& a, const Layout& l) {
        if (is_terrain) {
            terrain.Bind(a);
            a.mesh_revision = revision;
            return;
        }
        // The expanded model is the OBJ's positions, UVs and normals over the
        // original's other channels. Rebuilding it on every draw cost a pass over
        // every corner (more on Medium and High) and a fresh GPU upload each
        // frame. Keep it per replacement, keyed by the original's bytes and
        // layout, under an upload id so the GPU copy persists too.
        uint32_t count = uint32_t(obj.corners.size());
        uint64_t sig = 1469598103934665603ull;
        auto mix = [&](uint64_t w) { sig = (sig ^ w) * 1099511628211ull; sig ^= sig >> 29; };
        mix(revision);
        mix(a.buffer_count | uint64_t(uint16_t(l.uv)) << 8 | uint64_t(uint16_t(l.normal)) << 24);
        for (int r : {0, l.uv, l.normal}) {
            if (r < 0) continue;
            const auto& e = a.elements[r];
            mix(uint64_t(e.format) | uint64_t(e.buffer) << 16 | uint64_t(e.offset) << 32);
        }
        if (source_max < 0) for (uint32_t v : source) source_max = std::max<int64_t>(source_max, v);
        for (unsigned i = 0; i < a.buffer_count; ++i) {
            const auto& b = a.buffers[i];
            mix(b.stride);
            const size_t bytes = size_t(source_max + 1) * b.stride;
            const uint8_t* p = b.src;
            size_t k = 0;
            for (; k + 8 <= bytes; k += 8) {
                uint64_t w;
                std::memcpy(&w, p + k, 8);
                mix(w);
            }
            for (; k < bytes; ++k) mix(p[k]);
        }
        Expanded* slot = nullptr;
        for (auto& x : expanded)
            if (x.id && x.sig == sig) slot = &x;
        if (!slot) {
            slot = &expanded[0];
            for (auto& x : expanded)
                if (x.last < slot->last) slot = &x;
            slot->sig = sig;
            slot->id = ++upload_serial;
            Expand(a, l, count, slot->data);
        }
        slot->last = ++expand_clock;
        for (unsigned i = 0; i < a.buffer_count; ++i) {
            a.buffers[i].src = slot->data[i].data();
            a.buffers[i].bytes = uint32_t(slot->data[i].size());
        }
        a.mesh_upload_id = slot->id;
        a.mesh_revision = revision;
        a.vertex_count = count;
        a.strip = false;
        a.base_vertex = 0;
        a.draw_count = 0;
        // 16-bit indices when they fit: the persistent GPU mesh cache takes those.
        if (count <= 65535) {
            if (indices16.size() != obj.indices.size())
                indices16.assign(obj.indices.begin(), obj.indices.end());
            a.index16 = true;
            a.index_src = indices16.data();
        } else {
            a.index16 = false;
            a.index_src = obj.indices.data();
        }
        a.index_count = uint32_t(obj.indices.size());
    }

    struct Expanded {
        uint64_t sig = 0, id = 0, last = 0;
        std::array<std::vector<uint8_t>, 16> data;
    };
    std::array<Expanded, 3> expanded;  // a model met with a few vertex colour variants keeps each
    uint64_t expand_clock = 0;
    int64_t source_max = -1;
    std::vector<uint16_t> indices16;

    void Expand(const Assembled& a, const Layout& l, uint32_t count, std::array<std::vector<uint8_t>, 16>& out) {
        for (unsigned i = 0; i < a.buffer_count; ++i) {
            const auto& b = a.buffers[i];
            auto& dst = out[i];
            dst.resize(size_t(count) * b.stride);
            for (size_t j = 0; j < count; ++j) {
                const auto& c = obj.corners[j];
                auto p = dst.data() + j * b.stride;
                std::memcpy(p, b.src + size_t(source[c.v]) * b.stride, b.stride);
                if (a.elements[0].buffer == i)
                    std::memcpy(p + a.elements[0].offset, obj.positions[c.v].data(), 12);
                if (l.uv >= 0 && c.t >= 0 && a.elements[l.uv].buffer == i)
                    std::memcpy(p + a.elements[l.uv].offset, obj.uv[c.t].data(), 8);
                if (l.normal >= 0 && c.n >= 0 && a.elements[l.normal].buffer == i) {
                    auto e = a.elements[l.normal];
                    auto& n = obj.normals[c.n];
                    if (e.format == DXGI_FORMAT_R32_UINT) {
                        auto pack = [](float f, int max) {
                            return uint32_t(std::lround(std::clamp(f, -1.f, 1.f) * max)) & (2*max+1);
                        };
                        uint32_t bits = pack(n[0],1023) | (pack(n[1],1023)<<11) | (pack(n[2],511)<<22);
                        std::memcpy(p + e.offset, &bits, 4);
                    } else std::memcpy(p + e.offset, n.data(), 12);
                }
            }
        }
    }
};

// One directory scan per second should not have to stat thousands of
// generated sections. Keep a small index and read the bodies on demand.
struct ModelDetails {
    fs::file_time_type stamp{};
    uintmax_t size = 0;
    std::unordered_map<Key, Replacement> items;
    std::unordered_set<uint32_t> counts;

    void Update(const fs::path& path) {
        std::error_code ec;
        auto time = fs::last_write_time(path, ec);
        if (ec) {
            if (size) *this = {};
            return;
        }
        auto bytes = fs::file_size(path, ec);
        if (ec || (time == stamp && bytes == size)) return;
        *this = {};
        stamp = time;
        size = bytes;
        std::ifstream in(path, std::ios::binary);
        uint32_t header[2];
        if (!in.read(reinterpret_cast<char*>(header), 8) || std::memcmp(header, "RSP1", 4) ||
            header[1] > 65536 || 8 + 20*header[1] > bytes) return;
        std::vector<std::array<uint32_t, 5>> index(header[1]);
        if (!in.read(reinterpret_cast<char*>(index.data()), 20*header[1])) return;
        for (auto [lo, hi, count, offset, length] : index) {
            if (offset < 8 + 20*header[1] || length < 16 || length > kMaxBytes ||
                uint64_t(offset) + length > bytes || count < 3 || count > kMaxIndices) continue;
            Key key = (Key(hi) << 32) | lo;
            auto& file = items[key];
            file.path = path;
            file.bytes = length;
            file.offset = offset;
            file.is_terrain = true;
            counts.insert(count);
        }
        LOGR("mesh pack: %zu indexed model details", items.size());
    }
};

// Local, asset-verified native LOD aliases. The target RSM is not duplicated.
// Store original channel baselines and three weighted low-detail anchors per
// high-detail base vertex. This preserves original high-detail UVs and normals
// while transferring changes in the live draw's light/texture channels.
using Channels = std::array<int16_t,8>;
struct LodAnchor {
    std::array<uint16_t,3> index, weight;
};
static_assert(sizeof(LodAnchor)==12);
struct LodAlias {
    Key target = 0;
    std::vector<Channels> low, high;
    std::vector<LodAnchor> anchors;
    std::vector<Channels> last_live, transferred;
    bool warned = false, logged = false;
    bool Transfer(const Assembled& a) {
        if (!Terrain::Compatible(a) || a.vertex_count != low.size() || low.empty() || high.empty() || anchors.size()!=high.size()) return false;
        bool changed=last_live.size()!=low.size() || transferred.size()!=high.size();
        last_live.resize(low.size());
        for (size_t i=0;i<low.size();++i) {
            const auto* src=a.buffers[0].src+32*i+16;
            if (changed || std::memcmp(last_live[i].data(),src,16)) {
                std::memcpy(last_live[i].data(),src,16);changed=true;
            }
        }
        if (!changed) return true;
        transferred.resize(high.size());
        for (size_t i=0; i<high.size(); ++i) {
            const auto& map=anchors[i];
            Channels live[3];
            for (size_t j=0;j<3;++j) {
                if (map.index[j]>=low.size()) return false;
                live[j]=last_live[map.index[j]];
            }
            for (size_t k=0;k<8;++k) {
                int64_t delta=0;
                for (size_t j=0;j<3;++j)
                    delta+=int64_t(map.weight[j])*(int(live[j][k])-int(low[map.index[j]][k]));
                const int d=int((delta+(delta>=0 ? 32767 : -32767))/65535);
                transferred[i][k]=int16_t(std::clamp(int(high[i][k])+d,-32768,32767));
            }
        }
        return true;
    }
};
struct LodAliases {
    fs::file_time_type stamp{};
    uintmax_t size=0;
    std::unordered_map<Key,LodAlias> items;
    std::unordered_set<uint32_t> counts;
    bool Update(const fs::path& path) {
        std::error_code ec;
        auto time=fs::last_write_time(path,ec);
        if (ec) { if (!size || ec!=std::errc::no_such_file_or_directory) return false; *this={}; return true; }
        auto bytes=fs::file_size(path,ec);
        if (ec || (stamp==time && size==bytes)) return false;
        // Atomic publication: reject malformed or partial files in their entirety.
        LodAliases next; next.stamp=time; next.size=bytes;
        if (bytes<8 || bytes>(64ull<<20)) return false;
        std::ifstream in(path,std::ios::binary);
        uint32_t h[2];
        if (!in.read(reinterpret_cast<char*>(h),8) || std::memcmp(h,"RLA2",4) || h[1]>65536) return false;
        uint64_t remaining=bytes-8;
        for (uint32_t i=0; i<h[1]; ++i) {
            uint32_t v[7]; // source key lo/hi, target key lo/hi, draw count, low/high base counts
            if (remaining<sizeof(v) || !in.read(reinterpret_cast<char*>(v),sizeof(v))) return false;
            remaining-=sizeof(v);
            Key source=(Key(v[1])<<32)|v[0], target=(Key(v[3])<<32)|v[2];
            uint64_t payload=(uint64_t(v[5])+v[6])*sizeof(Channels)+uint64_t(v[6])*sizeof(LodAnchor);
            if (!source || !target || source==target || v[4]<3 || v[4]>kMaxIndices ||
                v[5]<3 || v[5]>65535 || v[6]<3 || v[6]>65535 || payload>remaining) return false;
            auto [it,added]=next.items.try_emplace(source);
            if (!added) return false;
            auto& x=it->second; x.target=target; x.low.resize(v[5]); x.high.resize(v[6]); x.anchors.resize(v[6]);
            if (!in.read(reinterpret_cast<char*>(x.low.data()),x.low.size()*sizeof(Channels)) ||
                !in.read(reinterpret_cast<char*>(x.high.data()),x.high.size()*sizeof(Channels)) ||
                !in.read(reinterpret_cast<char*>(x.anchors.data()),x.anchors.size()*sizeof(LodAnchor))) return false;
            for (const auto& anchor:x.anchors) {
                if (uint32_t(anchor.weight[0])+anchor.weight[1]+anchor.weight[2]!=65535) return false;
                for (auto ix:anchor.index) if (ix>=x.low.size()) return false;
            }
            remaining-=payload; next.counts.insert(v[4]);
        }
        if (remaining) return false;
        for (auto& [key,x]:next.items) if (next.items.contains(x.target)) return false; // no chains/cycles
        *this=std::move(next);
        LOGR("mesh pack: %zu native LOD aliases",items.size());
        return true;
    }
};

// Queued vertex copies move between render batches. Select a bucket by
// immutable draw data, then verify every position, normal and index below.
// A collision only costs a full Identify, never a different replacement.
Key IdentityBucket(const Assembled& a, uint32_t n) {
    Key k = (Key(n) << 32) | a.vertex_count;
    auto mix = [&](uint64_t word) { k = (k ^ word) * 1099511628211ull; };
    for (uint32_t i : {0u, a.vertex_count / 2, a.vertex_count - 1}) {
        uint64_t words[2];
        std::memcpy(words, a.buffers[0].src + size_t(i) * 32, sizeof(words));
        mix(words[0]);
        mix(words[1]);
    }
    if (a.index_count) {
        const size_t width = a.index16 ? 2 : 4;
        for (uint32_t i : {0u, n / 2, n - 1}) {
            uint32_t ix = 0;
            std::memcpy(&ix, static_cast<const uint8_t*>(a.index_src) + size_t(i) * width, width);
            mix(ix);
        }
    }
    return k;
}

struct IdentitySnapshot {
    Key key = 0;
    uint32_t count = 0, vertices = 0, stride = 0;
    uint16_t regs = 0;
    uint64_t decode = 0;
    int32_t base = 0;
    bool strip = false, indexed = false, index16 = false;
    std::array<VertexElement, 16> elements{};
    std::vector<uint8_t> data, indices;
    bool Matches(const Assembled& a, uint32_t n) const {
        if (count != n || vertices != a.vertex_count || stride != a.buffers[0].stride || regs != a.regs ||
            decode != a.decode || base != a.base_vertex || strip != a.strip || indexed != bool(a.index_count) ||
            index16 != a.index16 || std::memcmp(elements.data(), a.elements.data(), sizeof(elements))) return false;
        // Compare exactly the entire position/normal prefix; live UV/light channels are handled by Terrain::Bind.
        for (uint32_t i=0; i<vertices; ++i)
            if (std::memcmp(data.data()+size_t(i)*16, a.buffers[0].src+size_t(i)*stride, 16)) return false;
        return !indexed || (a.index_src && !std::memcmp(indices.data(), a.index_src, indices.size()));
    }
    void Capture(const Assembled& a, uint32_t n, Key k) {
        key=k; count=n; vertices=a.vertex_count; stride=a.buffers[0].stride; regs=a.regs;
        decode=a.decode; base=a.base_vertex; strip=a.strip; indexed=bool(a.index_count); index16=a.index16; elements=a.elements;
        data.resize(size_t(vertices)*16);
        for (uint32_t i=0; i<vertices; ++i) std::memcpy(data.data()+size_t(i)*16,a.buffers[0].src+size_t(i)*stride,16);
        indices.resize(indexed ? size_t(n)*(index16 ? 2 : 4) : 0);
        if (indexed) std::memcpy(indices.data(), a.index_src, indices.size());
    }
};

// Bounds are taken from the original indexed section. The tessellation of
// either replacement must never influence the switch point.
struct Bounds {
    Vec centre{}, extent{};
    bool Distant(const State& s, bool programmable, float distance) const {
        float squared = 0;
        for (int r = 0; r < 3; ++r) {
            float row[4]{};
            if (programmable) {
                // Same world rows and camera as the shadow and water passes.
                std::copy_n(s.vsc[96 + 14 + r].data(), 4, row);
                row[3] -= s.vsc[96 + 18][r];
            } else {
                // Fixed-function matrices use row vectors. World * View
                // already has the camera at the origin.
                for (int c = 0; c < 4; ++c)
                    for (int k = 0; k < 4; ++k)
                        row[c] += s.transforms[256][4*c+k] * s.transforms[2][4*k+r];
            }
            float position = row[3], radius = 0;
            for (int c = 0; c < 3; ++c) {
                position += row[c] * centre[c];
                radius += std::abs(row[c]) * extent[c];
            }
            const float gap = std::max(0.f, std::abs(position) - radius);
            squared += gap * gap;
        }
        return std::isfinite(squared) && squared >= distance * distance;
    }
};

struct Pack {
    ModelDetails details, local, lod;
    // Keep decoded sections for presets that leave either slot. Moving
    // indices avoids another disk read when a preset returns in either role.
    std::array<ModelDetails, 3> inactive;
    bool prefer_local = false;
    uint32_t normal_quality = 1, lod_quality = 3, lod_distance = 1500;
    LodAliases aliases, lod_aliases;
    std::unordered_map<Key, Bounds> bounds;
    bool Distant(Key key, const Assembled& a, const State& s, bool programmable) {
        if (!prefer_local || lod_quality >= normal_quality ||
            (!lod.items.contains(key) && !lod_aliases.items.contains(key) && !aliases.items.contains(key)))
            return false;
        auto it = bounds.find(key);
        if (it == bounds.end()) {
            Vec lo{1e30f,1e30f,1e30f}, hi{-1e30f,-1e30f,-1e30f};
            const uint32_t count = a.index_count ? a.index_count : a.draw_count;
            for (uint32_t i = 0; i < count; ++i) {
                int64_t v = i;
                if (a.index_count) {
                    uint32_t index = 0;
                    const size_t width = a.index16 ? 2 : 4;
                    std::memcpy(&index, static_cast<const uint8_t*>(a.index_src) + i * width, width);
                    v = int64_t(index) + a.base_vertex;
                }
                if (v < 0 || v >= a.vertex_count) return false;
                const Vec p = Read(a, 0, uint32_t(v));
                if (!Valid(p)) return false;
                for (int c = 0; c < 3; ++c) {
                    lo[c] = std::min(lo[c], p[c]);
                    hi[c] = std::max(hi[c], p[c]);
                }
            }
            Bounds b;
            for (int c = 0; c < 3; ++c) {
                b.centre[c] = (lo[c] + hi[c]) * .5f;
                b.extent[c] = (hi[c] - lo[c]) * .5f;
            }
            it = bounds.emplace(key, b).first;
        }
        return it->second.Distant(s, programmable, float(lod_distance));
    }
    fs::path root;
    bool enabled = false, dumping = false;
    Clock::time_point refresh{};
    std::unordered_map<Key, Replacement> files;
    std::unordered_set<uint32_t> counts;
    std::unordered_set<Key> dumped;
    uint64_t revision = 0;
    unsigned long long generation = 0;
    Original orig;
    std::unordered_map<Key, IdentitySnapshot> identities;
    size_t identity_bytes = 0;
    Replacement* Find(Key k, bool distant = false) {
        auto own=files.find(k);
        if (own != files.end() && !own->second.is_terrain) return &own->second;
        // Older packs subdivided the animated menu banner to 201x201.
        // Keep the native 51x51 grid for its vertex program, including the
        // shadow pass. Explicit OBJ edits above remain user-controlled.
        constexpr Key menuBanner = 0xd9ff112219e412e9ull;  // 6198 indices, ui_flag.x
        if (k == menuBanner) return nullptr;
        if (prefer_local) {
            if (distant) {
                auto lower = lod.items.find(k);
                if (lower != lod.items.end()) return &lower->second;
            }
            auto generated = local.items.find(k);
            if (generated != local.items.end()) return &generated->second;
        }
        if (own != files.end()) return &own->second;
        auto bundled=details.items.find(k);
        return bundled == details.items.end() ? nullptr : &bundled->second;
    }
    // Explicit OBJ edits are authoritative, even over generated aliases.
    bool BindAlias(Key key, Assembled& a, bool distant) {
        auto& table = distant && lod_aliases.items.contains(key) ? lod_aliases : aliases;
        auto it=table.items.find(key);
        if (it==table.items.end()) return false;
        auto* direct=Find(key, distant);
        if (direct && !direct->is_terrain) return false;
        auto& alias=it->second;
        auto* f=Find(alias.target, distant);
        if (!f || !f->is_terrain || (f->tried && !f->revision)) return false;
        if (!alias.Transfer(a)) {
            if (!alias.warned) LOGR("mesh pack: LOD alias %016llx has incompatible live layout; retaining original draw",(unsigned long long)key);
            alias.warned=true;
            return false;
        }
        auto& t=f->terrain;
        if (t.vertices.empty()) {
            Terrain decoded;
            if (!decoded.ReadFile(f->path,f->bytes,f->offset)) { f->tried=true; return false; }
            t=std::move(decoded);
        }
        if (t.vertices.size()-t.parents.size()!=alias.high.size()) return false;
        if (!f->revision) { f->tried=true; f->revision=++revision; }
        t.Bind(a,alias.transferred.data());
        a.mesh_revision=f->revision;
        a.mesh_alias_source_key = key;
        a.mesh_source_key = alias.target;
        if (!alias.logged) LOGR("mesh pack: native LOD %016llx -> refined %016llx (%zu triangles)",
            (unsigned long long)key,(unsigned long long)alias.target,t.indices.size()/3);
        alias.logged=true;
        return true;
    }
    Writer writer;

    void Scan() {
        static constexpr const char* names[] = {"low", "medium", "high"};
        const auto base = root / "replacement" / "_local";
        auto normal_path = base / names[normal_quality];
        // Older builds published an unlabelled pack. Keep it usable as
        // a normal fallback, never as a second copy of the distant model.
        std::error_code error;
        if (!fs::is_regular_file(normal_path / "local.rsp", error)) normal_path = base;
        auto load = [&](ModelDetails& models, const fs::path& dir) {
            auto stamp = models.stamp;
            auto size = models.size;
            const auto path = dir / "local.rsp";
            if (!models.items.empty() && models.items.begin()->second.path != path) {
                models = {};
                ++generation;
            }
            models.Update(path);
            if (stamp != models.stamp || size != models.size) ++generation;
        };
        if (prefer_local) {
            load(local, normal_path);
            if (lod_quality < normal_quality) {
                const auto dir = base / names[lod_quality];
                load(lod, dir);
                if (lod_aliases.Update(dir / "NativeLodAliases.rla")) ++generation;
            }
        }
        const auto old_stamp = details.stamp;
        const auto old_size = details.size;
        details.Update(root / "replacement" / "ModelDetails" / "ModelDetails.rsp");
        if (old_stamp != details.stamp || old_size != details.size) ++generation;
        std::unordered_set<uint32_t> next_counts;
        std::unordered_map<Key, Replacement> next;
        std::error_code ec;
        auto options = fs::directory_options::skip_permission_denied;
        for (fs::recursive_directory_iterator it(root / "replacement", options, ec), end;
             !ec && it != end; it.increment(ec)) {
            auto& entry = *it;
            std::error_code err;
            if (!entry.is_regular_file(err)) continue;
            auto name = entry.path().filename().u8string();
            std::string s(name.begin(), name.end());
            auto pos = s.find('_');
            if (pos == s.npos || s.size() != pos + 21) continue;
            const char* ext = s.c_str() + pos + 17;
            bool terrain = !_stricmp(ext, ".rsm");
            if (!terrain && _stricmp(ext, ".obj")) continue;
            uint32_t n = 0;
            Key key = 0;
            auto first = s.data(), sep = first + pos;
            auto nr = std::from_chars(first, sep, n);
            auto hash = std::from_chars(sep+1, sep+17, key, 16);
            if (!n || nr.ec != std::errc() || nr.ptr != sep || hash.ec != std::errc() || hash.ptr != sep+17)
                continue;
            auto time = entry.last_write_time(err);
            if (err) continue;
            auto bytes = entry.file_size(err);
            if (err) continue;
            next_counts.insert(n);
            auto [item, added] = next.try_emplace(key);
            // An explicit OBJ edit wins over the generated terrain for this key.
            if (!added && (terrain != item->second.is_terrain ? terrain : entry.path() >= item->second.path))
                continue;
            item->second = Replacement{entry.path(), time, bytes, terrain};
        }
        if (ec) return; // A partial scan must not drop live replacements.
        bool changed = next.size() != files.size();
        for (auto& [k, file] : next) {
            auto old = files.find(k);
            if (old != files.end() && old->second.path == file.path && old->second.time == file.time &&
                old->second.bytes == file.bytes) file = std::move(old->second);
            else changed = true;
        }
        if (changed) ++generation;
        if (next.size() != files.size()) LOGR("mesh pack: %zu replacements", next.size());
        files.swap(next);
        counts.swap(next_counts);
        auto table = root / "replacement" / "NativeLodAliases.rla";
        if (prefer_local && local.size) table = normal_path / "NativeLodAliases.rla";
        if (aliases.Update(table)) ++generation;
    }
};
Pack pack;
}  // namespace

unsigned long long Generation() { return pack.generation; }

bool CaptureDraw(const Assembled& a, unsigned long long& key, MeshData& out) {
    const uint32_t n = a.index_count ? a.index_count : a.draw_count;
    if (n < 3 || n > kMaxIndices || a.vertex_count > kMaxVertices || a.pretransformed || a.topology != Topology::Triangles)
        return false;
    Layout l;
    if (!Attributes(a, l)) return false;
    Original o;
    if (!o.Identify(a, l, n)) return false;
    key = o.key;
    out = {};
    out.uv = l.uv >= 0, out.normals = l.normal >= 0;
    out.v.reserve(o.source.size() * 8);
    for (uint32_t i : o.source) {
        Vec p = Read(a, 0, i), nn{0, 1, 0}, t{0, 0, 0};
        if (!Valid(p)) return false;
        if (l.normal >= 0) nn = Read(a, l.normal, i);
        if (l.uv >= 0) t = Read(a, l.uv, i);
        out.v.insert(out.v.end(), {p[0], p[1], p[2], nn[0], nn[1], nn[2], t[0], t[1]});
    }
    for (size_t i = 0; i + 2 < o.sequence.size(); i += a.strip ? 1 : 3) {
        uint32_t x = o.sequence[i], y = o.sequence[i + 1], z = o.sequence[i + 2];
        if (x == y || x == z || y == z) continue;
        if (a.strip && (i & 1)) std::swap(x, y);
        out.tri.insert(out.tri.end(), {x, y, z});
    }
    return !out.tri.empty();
}

bool LoadObj(const fs::path& path, MeshData& out) {
    Obj obj;
    if (!obj.Load(path)) return false;
    out = {};
    out.uv = !obj.uv.empty(), out.normals = !obj.normals.empty();
    out.v.reserve(obj.corners.size() * 8);
    for (const Corner& c : obj.corners) {
        Vec p = obj.positions[size_t(c.v)];
        Vec nn = c.n >= 0 ? obj.normals[size_t(c.n)] : Vec{0, 1, 0};
        Vec t = c.t >= 0 ? obj.uv[size_t(c.t)] : Vec{0, 0, 0};
        out.v.insert(out.v.end(), {p[0], p[1], p[2], nn[0], nn[1], nn[2], t[0], t[1]});
    }
    out.tri = obj.indices;
    return !out.tri.empty();
}

fs::path Root() { return pack.root; }

bool LoadReplacement(unsigned long long key, MeshData& out, const MeshData* original) {
    const Replacement* r = nullptr;
    for (const ModelDetails* m : {&pack.details, &pack.local, &pack.lod}) {
        auto it = m->items.find(key);
        if (it != m->items.end()) {
            r = &it->second;
            break;
        }
    }
    if (!r) {
        auto it = pack.files.find(key);
        if (it != pack.files.end()) r = &it->second;
    }
    if (!r) return false;
    if (!r->is_terrain) return LoadObj(r->path, out);
    Terrain t;
    if (!t.ReadFile(r->path, r->bytes, r->offset)) return false;
    // a midpoint vertex where the file adds one: halfway between its two parents
    const size_t base = t.vertices.size() - t.parents.size();
    for (size_t i = 0; i < t.parents.size(); ++i) {
        const auto [a0, a1] = t.parents[i];
        for (int c = 0; c < 3; ++c)
            t.vertices[base + i].position[c] = .5f * (t.vertices[a0].position[c] + t.vertices[a1].position[c]);
    }
    out = {};
    out.normals = true, out.uv = false;
    std::vector<float> nrm(t.vertices.size() * 3, 0.0f);
    for (size_t i = 0; i + 2 < t.indices.size(); i += 3) {
        const Vec& p0 = t.vertices[t.indices[i]].position;
        const Vec& p1 = t.vertices[t.indices[i + 1]].position;
        const Vec& p2 = t.vertices[t.indices[i + 2]].position;
        const float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
        const float e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
        const float fn[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        for (int k = 0; k < 3; ++k)
            for (int c = 0; c < 3; ++c) nrm[size_t(t.indices[i + k]) * 3 + c] += fn[c];
    }
    out.v.reserve(t.vertices.size() * 8);
    for (size_t i = 0; i < t.vertices.size(); ++i) {
        float* n = &nrm[i * 3];
        const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (l > 1e-12f) n[0] /= l, n[1] /= l, n[2] /= l; else n[1] = 1;
        const Vec& p = t.vertices[i].position;
        out.v.insert(out.v.end(), {p[0], p[1], p[2], n[0], n[1], n[2], 0.0f, 0.0f});
    }
    out.tri.assign(t.indices.begin(), t.indices.end());
    if (original && original->uv && original->v.size() == base * 8) {
        for (size_t i = 0; i < base; ++i)
            out.v[i * 8 + 6] = original->v[i * 8 + 6], out.v[i * 8 + 7] = original->v[i * 8 + 7];
        for (size_t i = 0; i < t.parents.size(); ++i) {
            const auto [a0, a1] = t.parents[i];
            for (int c = 6; c < 8; ++c)
                out.v[(base + i) * 8 + c] = .5f * (out.v[size_t(a0) * 8 + c] + out.v[size_t(a1) * 8 + c]);
        }
        out.uv = true;
    }
    return !out.tri.empty();
}

void Replacements(std::vector<std::pair<unsigned long long, fs::path>>& out) {
    out.clear();
    for (const auto& [k, r] : pack.files) out.push_back({k, r.path});
    for (const ModelDetails* m : {&pack.details, &pack.local, &pack.lod})
        for (const auto& [k, r] : m->items)
            if (!pack.files.contains(k)) out.push_back({k, r.path});
}

unsigned FoliageProfile(const Assembled& a) {
    // The same atlas covers cargo, rocks, trunks and fronds. Only known
    // vegetation sections with the original packed UV layout can move.
    if (!Terrain::Compatible(a)) return 0;
    Key key = a.mesh_source_key;
    if (!key) {
        // Native draws have no pack key. Restrict identification to the
        // original strip sizes, then verify the full model identity.
        switch (a.index_count) {
            case 499: case 508: case 529: case 717:
            case 385: case 388: case 706:
            case 298: case 352: case 394:
            case 165: case 166: case 237: break;
            default: return 0;
        }
        Layout layout;
        if (!a.strip || a.vertex_count > kMaxVertices || !Attributes(a, layout) ||
            !pack.orig.Identify(a, layout, a.index_count)) return 0;
        key = pack.orig.key;
    }
    // Draw keys from NativeLodInventory. Values select the raw v2.x
    // atlas ranges in FoliageShift, before the guest transforms the UVs.
    switch (key) {
        case 0xcf01d2b93f81442aull: case 0xce11fd48de834f2dull:
        case 0x03392e59b021dc1aull: case 0x03a7f3b597296b37ull:
        case 0x27d5c3bc88bb1e40ull: case 0x44be01ddb1d3f3fdull:
        case 0x710d8439697b6bceull: case 0xa9d610149d50926dull:
        case 0xb2205fd0db6fb465ull: case 0xc274a99ee9a7da67ull:
        case 0xe4319a75b23d8d47ull: return 1;  // Sea Haven palms
        case 0x765792cf037d0c90ull: case 0x2352cf8128a4616eull:
        case 0x06b03ddb750a2fc2ull: return 2;  // Chicago trees
        case 0x6af613d8dc716b3eull: case 0xcd2e60262db3f4b5ull:
        case 0xd5a89a86550541fcull: return 3;  // Lost City trees
        case 0xd197d1da5c30d485ull: case 0x9162543e17a38606ull:
        case 0x9290d7a93dab047full: return 4;  // Arizona sage
        default: return 0;
    }
}

void Update() {
    const auto& s = app::Get();
    const auto normal = std::min(2u, s.mesh_quality);
    const auto lod = s.mesh_lod_quality < normal ? s.mesh_lod_quality : 3u;
    // Vanilla (3) draws the game's own meshes, like refined meshes off
    const bool local = s.local_meshes && s.mesh_quality < 3;
    if (pack.prefer_local != local || pack.normal_quality != normal || pack.lod_quality != lod) {
        if (pack.prefer_local && local) {
            std::swap(pack.local, pack.inactive[pack.normal_quality]);
            if (pack.lod_quality < pack.normal_quality) std::swap(pack.lod, pack.inactive[pack.lod_quality]);
            std::swap(pack.local, pack.inactive[normal]);
            if (lod < normal) std::swap(pack.lod, pack.inactive[lod]);
        } else {
            pack.local = {};
            pack.lod = {};
            pack.inactive = {};
        }
        pack.prefer_local = local;
        pack.normal_quality = normal;
        pack.lod_quality = lod;
        pack.refresh = {};
        pack.aliases = {};
        pack.lod_aliases = {};
        pack.bounds.clear();
        ++pack.generation;
    }
    pack.lod_distance = s.mesh_lod_distance;
    if (pack.enabled != s.custom_meshes) ++pack.generation;
    auto now = Clock::now();
    bool changed = pack.enabled != s.custom_meshes || pack.dumping != s.dump_meshes;
    if (!changed && (now < pack.refresh || (!pack.enabled && !pack.dumping))) return;
    pack.refresh = now + std::chrono::seconds(1);
    pack.enabled = s.custom_meshes;
    pack.dumping = s.dump_meshes;
    if (changed) {
        pack.root = app::ExeDir() / "meshes";
        std::error_code ec;
        if (pack.enabled) fs::create_directories(pack.root / "replacement", ec);
        if (pack.dumping) fs::create_directories(pack.root / "dumps", ec);
        if (ec) LOGE("mesh pack: could not create folder (%d)", ec.value());
        if (!pack.dumping) pack.dumped.clear();
    }
    if (pack.enabled) pack.Scan();
    else {
        pack.identities.clear(); pack.identity_bytes=0;
        pack.details = {};
        pack.inactive = {};
        pack.lod = {};
        pack.lod_aliases = {};
        pack.bounds.clear();
        pack.local = {};
        pack.aliases = {};
        pack.files.clear();
        pack.counts.clear();
    }
}

void PrewarmLooseTerrain() {
    if (!pack.enabled) return;
    constexpr uint64_t budget = 64ull << 20;
    std::vector<std::pair<Key, Replacement*>> candidates;
    // Only decode the winning replacement. Generated terrain shares a lazy
    // index with small props, so bound file opens as well as decoded bytes.
    auto collect = [&](auto& entries, bool distant = false) {
        for (auto& [key, f] : entries)
            if (f.is_terrain && !f.tried && f.terrain.vertices.empty() && f.bytes <= kMaxBytes &&
                pack.Find(key, distant) == &f)
                candidates.emplace_back(key, &f);
    };
    collect(pack.files);
    if (pack.prefer_local) {
        collect(pack.local.items);
        collect(pack.lod.items, true);
    }
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
        if (a.second->bytes != b.second->bytes) return a.second->bytes > b.second->bytes;
        return a.first < b.first;
    });
    uint64_t reserved = 0;
    unsigned count = 0;
    size_t reads = 0;
    for (auto& entry : candidates) {
        auto& f = *entry.second;
        // Expanded terrain vertices are 32 bytes versus the file's 16-byte
        // position/normal records, so 2x on-disk bytes bounds the decoded body.
        if (f.bytes * 2 > budget - reserved) continue;
        Terrain decoded;
        if (++reads > 128) break;
        if (!decoded.ReadFile(f.path, f.bytes, f.offset)) continue;
        reserved += f.bytes * 2;
        f.terrain = std::move(decoded);
        ++count;
    }
    if (count) LOGR("mesh pack: predecoded %u active mesh sections before first world, <=%llu MiB decoded estimate",
                    count, (unsigned long long)((reserved + (1ull<<20)-1) >> 20));
}

void Apply(Assembled& a, bool depth_write, const State& state, bool programmable, bool skinned) {
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    bool save = pack.dumping && depth_write && pack.dumped.size() < kMaxDumps;
    if (!save && !pack.counts.contains(n) && !pack.details.counts.contains(n) && !pack.local.counts.contains(n) &&
        !pack.lod.counts.contains(n) && !pack.aliases.counts.contains(n) && !pack.lod_aliases.counts.contains(n)) return;
    if (n < 3 || n > kMaxIndices || a.vertex_count > kMaxVertices || a.pretransformed ||
        a.topology != Topology::Triangles) return;
    Layout l;
    auto& orig = pack.orig;
    if (!Attributes(a, l)) return;
    // RSM identity contains position and packed normal only for this exact layout.
    const bool auxiliary = Terrain::Auxiliary(a) && Terrain::Primary(a);
    // A newly installed exact-layout edit must override even a cached primary match.
    const bool exact_first = auxiliary && (save || pack.counts.contains(n));
    const bool snapshot = !skinned && app::Get().mesh_gpu_cache && !save && !exact_first &&
        (a.buffer_count==1 || auxiliary) && a.buffers[0].stride==32 &&
        (a.regs==63 || auxiliary) && l.uv<0 && l.normal==1 && a.elements[0].format==DXGI_FORMAT_R32G32B32_FLOAT &&
        a.elements[0].offset==0 && a.elements[1].format==DXGI_FORMAT_R32_UINT && a.elements[1].offset==12 &&
        ((a.decode>>4)&15)==kDecodePacked && (!a.index_count || a.index_src) &&
        a.vertex_count >= 3 && size_t(a.vertex_count)*16+size_t(n)*(a.index16 ? 2 : 4) <= 512u*1024u;
    const Key bucket = snapshot ? IdentityBucket(a,n) : 0;
    if (snapshot) {
        auto it=pack.identities.find(bucket);
        if (it!=pack.identities.end() && it->second.Matches(a,n)) {
            // Check the current pack each time: live OBJ edits still take priority.
            const bool distant = pack.Distant(it->second.key, a, state, programmable);
            if (pack.BindAlias(it->second.key, a, distant)) return;
            Replacement* f=pack.Find(it->second.key, distant);
            if (f && f->is_terrain && f->revision) {
                a.mesh_source_key = it->second.key;
                f->Bind(a,l);
                return;
            }
        }
    }
    if (!orig.Identify(a, l, n, auxiliary && !exact_first)) return;
    if (save && !pack.dumped.contains(orig.key)) {
        Dump d;
        char filename[48];
        std::snprintf(filename, sizeof(filename), "%u_%016llx.obj", n, (unsigned long long)orig.key);
        d.path = pack.root / "dumps" / filename;
        std::error_code ec;
        if (fs::exists(d.path, ec) || !d.Capture(a, orig, l) || pack.writer.Push(std::move(d))) {
            pack.dumped.insert(orig.key);
            if (pack.dumped.size() == kMaxDumps) LOGR("mesh dump: reached %zu keys, toggle saving to resume", kMaxDumps);
        }
    }
    // Preserve exact-layout OBJ overrides and dump names. Only retry
    // known auxiliary declarations against the pack's primary stream key.
    if (exact_first && !pack.files.contains(orig.key) && !orig.Identify(a, l, n, true)) return;
    // Snapshot the incoming draw before alias binding changes its buffers.
    const bool distant = pack.Distant(orig.key, a, state, programmable);
    const bool alias = !skinned && (pack.aliases.items.contains(orig.key) || pack.lod_aliases.items.contains(orig.key));
    auto* match = pack.Find(orig.key, distant);
    if (skinned && match) {
        // only the player's own OBJ for it
        auto own = pack.files.find(orig.key);
        if (own == pack.files.end() || &own->second != match || match->is_terrain) match = nullptr;
    }
    if (snapshot && (alias || (match && match->is_terrain))) {
        if (pack.identities.size() >= 8192 || pack.identity_bytes >= (32u<<20)) {
            pack.identities.clear(); pack.identity_bytes=0;
        }
        auto& entry=pack.identities[bucket];
        pack.identity_bytes -= entry.data.size()+entry.indices.size();
        entry.Capture(a,n,orig.key);
        pack.identity_bytes += entry.data.size()+entry.indices.size();
    }
    if (alias && pack.BindAlias(orig.key, a, distant)) return;
    if (!match) return;
    auto& file = *match;
    if (!file.tried) {
        file.tried = true;
        if (file.Prepare(orig, a)) {
            file.revision = ++pack.revision;
            size_t indices = file.is_terrain ? file.terrain.indices.size() : file.obj.indices.size();
            if (!file.offset) LOGR("mesh pack: %016llx loaded %zu triangles", (unsigned long long)orig.key, indices/3);
        } else {
            file.obj = {};
            file.terrain = {};
            LOGE("mesh pack: invalid or incompatible replacement %016llx, using original", (unsigned long long)orig.key);
        }
    }
    // One replacement per draw. Raster and ray tracing share the result.
    if (file.revision) {
        a.mesh_source_key = orig.key;
        file.Bind(a, l);
    }
}

}  // namespace gpu::meshpack
