// The game's particle hooks feeding the modern particle system (particle_bridge.h). The hooks run on the game's
// thread; the renderer takes the births once a frame (gpu/particle_effects.h TakeSpawns)
#include "common/particle_bridge.h"

#include "app/app.h"
#include "core/log.h"
#include "gpu/particle_effects.h"
#include "gpu/post_fx.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace particle_bridge {
namespace {
struct EmitterInfo {
    gpu::particles::Family family = gpu::particles::Family::Unknown;
    uint32_t generation = 0;
    char texture[24] = {};
};
// what went through the hooks since the last report, by texture (particle_diagnostics)
struct Seen {
    uint32_t loads = 0, births = 0, releases = 0;
    gpu::particles::Family family = gpu::particles::Family::Unknown;
};

std::mutex g_lock;
std::unordered_map<uint32_t, EmitterInfo> g_emitters;
uint32_t g_generation = 0;
std::map<std::string, Seen> g_seen;
std::chrono::steady_clock::time_point g_told{};

// every few seconds with particle_diagnostics on: which textures made particles through the hooks (g_lock held)
void Report() {
    const auto now = std::chrono::steady_clock::now();
    if (now - g_told < std::chrono::seconds(5)) return;
    g_told = now;
    if (g_seen.empty()) return;
    std::vector<std::pair<std::string, Seen>> seen(g_seen.begin(), g_seen.end());
    std::sort(seen.begin(), seen.end(), [](const auto& a, const auto& b) { return a.second.births > b.second.births; });
    std::string line;
    for (size_t i = 0; i < seen.size() && i < 24; i++) {
        char part[96];
        std::snprintf(part, sizeof part, "%s%s %s %u", i ? ", " : "", seen[i].first.c_str(),
                      gpu::particles::FamilyName(seen[i].second.family), seen[i].second.births);
        line += part;
    }
    uint32_t loads = 0, releases = 0;
    for (const auto& s : seen) loads += s.second.loads, releases += s.second.releases;
    LOGR("particle hooks: %zu textures made particles (5 s): %s; %u emitters loaded, %u released, %zu live", seen.size(),
         line.c_str(), loads, releases, g_emitters.size());
    g_seen.clear();
}
}  // namespace

void Emitter(uint32_t emitter, const char* texture) {
    const gpu::particles::Family f = gpu::particles::FamilyByName(texture);
    std::lock_guard lock(g_lock);
    if (g_emitters.size() > 16384) g_emitters.clear();  // reloads that never released: start over
    EmitterInfo& e = g_emitters[emitter];
    e.family = f;
    e.generation = ++g_generation;
    std::snprintf(e.texture, sizeof e.texture, "%s", texture ? texture : "");
    if (app::Get().particle_diagnostics) {
        Seen& s = g_seen[e.texture];
        s.loads++;
        s.family = f;
    }
}

void Release(uint32_t emitter) {
    std::lock_guard lock(g_lock);
    auto it = g_emitters.find(emitter);
    if (it == g_emitters.end()) return;
    if (app::Get().particle_diagnostics) g_seen[it->second.texture].releases++;
    g_emitters.erase(it);
}

void Born(uint32_t emitter, uint32_t particle, const float pos[3], const float vel[3], float life) {
    const bool diagnostics = app::Get().particle_diagnostics;
    if (!app::ParticlesModern() && !diagnostics) return;
    gpu::particles::Spawn s{};
    {
        std::lock_guard lock(g_lock);
        auto it = g_emitters.find(emitter);
        if (it == g_emitters.end()) return;
        s.family = it->second.family;
        s.generation = it->second.generation;
        std::memcpy(s.texture, it->second.texture, sizeof s.texture);
        if (diagnostics) {
            Seen& seen = g_seen[it->second.texture];
            seen.births++;
            seen.family = s.family;
            Report();
        }
    }
    if (!app::ParticlesModern()) return;
    if (s.family == gpu::particles::Family::Unknown || s.family == gpu::particles::Family::Card) return;
    for (int c = 0; c < 3; c++) {
        if (!std::isfinite(pos[c]) || !std::isfinite(vel[c]) || std::fabs(pos[c]) > 1e6f) return;
        s.pos[c] = pos[c];
        s.vel[c] = vel[c];
    }
    s.emitter = emitter;
    s.particle = particle;
    s.life = std::isfinite(life) && life > 0 && life < 3600 ? life : 0.0f;
    s.time = gpu::g_game_clock ? gpu::g_game_clock() : 0.0;
    gpu::particles::PushSpawn(s);
}

}  // namespace particle_bridge
