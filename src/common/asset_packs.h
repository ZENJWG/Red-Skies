#pragma once
#include <string>

namespace asset_packs {
void Start(bool meshes, bool materials = false, bool videos = false);
void Stop();
void ConvertPngs();
void Cycle(std::string& selection, int direction);
bool Busy();
std::string Status();
}
