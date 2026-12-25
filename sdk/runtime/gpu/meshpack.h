#pragma once
#include <filesystem>
#include <utility>
#include <vector>

namespace gpu {
struct Assembled;
struct State;

namespace meshpack {
// Render thread only. Refresh settings and the list of mesh files once per frame.
void Update();
// Changes only when replacement availability/content changes, not on each scan.
unsigned long long Generation();
// Select the authored leaf region from the native model identity, including with replacements off.
unsigned FoliageProfile(const Assembled& a);
// Startup only: bounded decode of loose terrain replacements, with live layout validation deferred to Apply.
void PrewarmLooseTerrain();
// Replace a depth-tested triangle draw in place. Only save depth-writing originals.
// skinned: the draw's vertex program moves each vertex by its own bones; only explicit OBJ edits apply to it,
// never generated (refined, LOD, bundled detail) meshes or aliases
void Apply(Assembled& a, bool depth_write, const State& state, bool programmable, bool skinned = false);

// the model viewer's: a mesh as triangles, 8 floats a vertex (position, normal, texture coordinate), 3 indices a face
struct MeshData {
    std::vector<float> v;
    std::vector<uint32_t> tri;
    bool normals = false, uv = false;
};
// a draw's mesh as it is now (the game's, or a replacement bound into it) and the key the pack names it by (the
// game's own, as the dumps and replacement files are named); false when its layout does not read
bool CaptureDraw(const Assembled& a, unsigned long long& key, MeshData& out);
// an OBJ file (a dump or a replacement) read as the pack reads it
bool LoadObj(const std::filesystem::path& path, MeshData& out);
// a generated replacement (an RSM1 item of the pack's bundles, local.rsp and ModelDetails.rsp) read from disk with no
// draw: its shape and triangles (normals from its faces; no UVs, which come from the live draw)
// original: the game's own section (read from its files, the same vertices in the same order): its texture
// coordinates carried over, each added vertex's halfway between its two parents' as the live draw's are
bool LoadReplacement(unsigned long long key, MeshData& out, const MeshData* original = nullptr);
// the pack's folder (its dumps under dumps\), and every replacement it holds with its file: the player's own OBJ files
// and the generated meshes (refined, local, LOD)
std::filesystem::path Root();
void Replacements(std::vector<std::pair<unsigned long long, std::filesystem::path>>& out);
}  // namespace meshpack
}  // namespace gpu
