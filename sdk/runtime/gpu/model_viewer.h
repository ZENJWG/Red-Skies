#pragma once
// The model viewer (the in-game menu's Cheats, beside the particle viewer): every mesh the game has drawn this
// session (caught as it draws them), every mesh dumped to the mesh pack's dumps\ folder and every replacement the pack
// holds, each shown alone on a black screen with the texture it is drawn with, turned by an orbiting camera. A mesh
// with a Red Skies version (a replacement mesh, or a texture pack image for its texture) shows the game's own beside
// it: Vanilla on the left, Red Skies on the right. The menu sets the atomics; the renderer (d3d12 ModelViewerFrame)
// keeps the catalogue and publishes its list.
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace gpu::model_viewer {

inline std::atomic<bool> g_on{false};
inline std::atomic<int> g_entry{0};         // in the published list
inline std::atomic<int> g_filter{0};        // 0 every mesh, 1 those with a Red Skies version, 2 those seen this session
inline std::atomic<int> g_compare{0};       // 0 Vanilla | Red Skies, 1 Red Skies only, 2 Vanilla only
inline std::atomic<bool> g_textured{true};  // the texture drawn (off: the bare shape, lit)
inline std::atomic<bool> g_pbr{true};       // the texture pack's material map (_rs) lights the Red Skies side, as in game
inline std::atomic<int> g_wire{0};          // 0 off, 1 the triangles' edges over the shaded mesh, 2 edges only (a dim fill)
inline std::atomic<bool> g_turntable{false};
inline std::atomic<float> g_yaw{0.7f}, g_pitch{0.3f}, g_zoom{1.0f};
inline void ResetView() { g_yaw = 0.7f, g_pitch = 0.3f, g_zoom = 1.0f; }

// one mesh of the catalogue, as the menu lists it
struct Item {
    std::string name;  // <index count>_<key>, as its dump and replacement files are named
    bool seen = false;     // drawn this session (its texture known)
    bool vanilla = false;  // the game's own mesh known (drawn, or dumped)
    bool custom = false;   // a Red Skies version: a replacement mesh or a texture pack image
    uint32_t triangles = 0;
};
inline std::mutex g_lock;
inline std::vector<Item> g_items;          // under g_lock
inline std::atomic<uint32_t> g_version{0};  // counted up when the list changes
inline std::atomic<bool> g_split{false};    // the renderer's: the screen is split now
inline std::atomic<int> g_pbr_kind{0};      // the renderer's: 0 none, 1 the texture's material map, 2 automatic (from the texture)
inline std::atomic<uint32_t> g_shown_tris[2] = {};  // the triangles drawn on each side (vanilla, Red Skies)

inline std::vector<Item> Items() {
    std::lock_guard<std::mutex> l(g_lock);
    return g_items;
}

}  // namespace gpu::model_viewer
