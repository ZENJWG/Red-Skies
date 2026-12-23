#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <dxgiformat.h>

#include "gpu/texture.h"

// Texture packs and texture dumps. A console texture is named by a hash of its level 0 bytes, size and format; an
// image in textures\replacement\ beside the exe with that hash in its name is drawn in its place at any resolution,
// and textures\dumps\ gets each texture once as a PNG or DDS file to edit or upscale.
namespace gpu::texturedumper {

// rows tightly packed, block rows for the BC formats
struct Level {
    std::vector<uint8_t> px;
    uint32_t pitch = 0;
};

// level 0 first
struct Image {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<Level> levels;
};

enum class Lookup { None, Loading, Ready };

// latches the texture settings, the render thread's, and lists the pack again once its files changed.
// true then: every pack image loads anew, GPU copies made before are stale
bool Update();
void ConvertFolder(const std::filesystem::path& dir, bool removeSources);
void SetTextureBuildActive(bool active);
bool ConversionBusy();
std::string ConversionStatus();
// changes with any texture setting: every texture's key and pack image are looked up again
uint32_t Generation();
// replacement on and the pack holds images
bool Replacing();

// the name of a texture's bytes, a P8 texture's with its 256 colours; 0 when neither the pack nor dumping applies
uint64_t Key(const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest, const uint32_t* palette);

// what the draw binding textures now uses them for: the folder a texture dumped by it goes to (texture_dump_sorted)
enum class DumpKind : uint8_t { World, Particles, Hud, Menus };
void SetDumpKind(DumpKind kind);
// the sorted dump's folder names (under textures\dumps), and the record of each texture's folder there, from which
// the launcher's dump of the disc sorts too: "<file name>\t<folder>" lines
const char* DumpFolder(DumpKind kind);
constexpr const char* kDumpRecord = "categories.txt";
// once per key while dumping: PNG level 0, or DDS with every level in the format the renderer uploads
void Dump(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette);

// dumping: the linear 2D textures the screen draws (the fonts and menu pictures the game loads itself) are dumped by
// DumpScreen once they hold still, as Dump leaves linear ones out
bool DumpingScreen();
// once per key: level 0 as a PNG into textures\dumps\, unless the pack already holds it (4 to 4096 texels a side)
void DumpScreen(const TextureDesc& d, const uint8_t* guest, const uint32_t* palette);

// Ready moves the image into out; the first ask starts loading it off the calling thread.
// None: replacement off, no pack image for key, or its file did not load
// immediate: decode matched screen art before its first draw, even if a worker was queued.
Lookup Take(uint64_t key, Image& out, bool immediate = false);
// the pack's images, and how many of them are still being decoded
size_t PackFiles();
// material maps: <name>_rs beside (or anywhere under) the pack's images, named for the same texture: R the normal's x,
// G its y (up, as OpenGL), B roughness, A metallic (none without alpha). Its key for Take, 0 when the
// texture has none; and how many the pack holds
uint64_t MaterialKey(uint64_t key);
size_t MaterialMaps();
size_t PackDecoding();

// For tools outside the game (the dump of the disc's own textures, src/common/game_dump), on a thread with COM up:
// the key the game will give these level-0 bytes; the pack file name for it (<w>x<h>_<key>_<format>.png)
uint64_t KeyOf(const TextureDesc& d, const uint8_t* guest, const uint32_t* palette = nullptr);
std::string NameOf(uint64_t key, const TextureDesc& d);
// level 0 as BGRA, rows packed; false for a format the renderer does not upload
bool DecodeBgra(const TextureDesc& d, const uint8_t* guest, std::vector<uint8_t>& bgra);
bool ReadBgra(const std::filesystem::path& path, std::vector<uint8_t>& bgra, uint32_t& w, uint32_t& h);
bool WriteBgra(const std::filesystem::path& path, const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h);
// high-quality cubic resize
bool ScaleBgra(const std::vector<uint8_t>& in, uint32_t w, uint32_t h, std::vector<uint8_t>& out, uint32_t w2,
               uint32_t h2);

// a BGRA image, rows packed, as a PNG file, written on a thread of its own; done(true) once written, done(false) if not
void WritePngAsync(std::filesystem::path path, std::vector<uint8_t> bgra, uint32_t w, uint32_t h, void (*done)(bool));
// an HDR picture as a PNG the same way: 16-bit RGB, rows packed, already PQ encoded in Rec. 2020 primaries, the file
// marked so by its cICP chunk (PNG third edition: primaries 9, transfer 16, full range) for HDR viewers
void WriteHdrPngAsync(std::filesystem::path path, std::vector<uint16_t> rgb16, uint32_t w, uint32_t h,
                      void (*done)(bool));
// the same picture (16-bit RGB, PQ in Rec. 2020) as a lossless JPEG XR the way Windows keeps HDR stills: scRGB, linear
// Rec. 709 half floats with 1 at 80 nits
void WriteHdrJxrAsync(std::filesystem::path path, std::vector<uint16_t> rgb16, uint32_t w, uint32_t h,
                      void (*done)(bool));

}  // namespace gpu::texturedumper
