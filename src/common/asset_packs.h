#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace asset_packs {
enum class Pack { Meshes, Textures };
enum class Phase { Idle, Downloading, Checking, Extracting, Installing, Done, Failed };
struct State {
    Phase phase = Phase::Idle;
    Pack pack = Pack::Meshes;
    uint64_t received = 0, total = 0;
    std::string message;
};
// Call Start/TakeInstalled/Join from the launcher UI thread only. Worker never modifies app settings.
bool Start(Pack pack, const std::filesystem::path& local_archive = {});
State Status();
bool Busy();
bool AlreadyInstalled(Pack pack); // skip repeat downloads in external launcher setup
void Cancel(); // during download only; no cancellation during the directory swap
void Join();
bool TakeInstalled(Pack& pack);
}
