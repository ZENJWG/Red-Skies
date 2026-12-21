#pragma once
// Low latency at the frame's start by the graphics card maker's own driver technology, for the low_latency setting:
//   NVIDIA Reflex    Streamline's sl.reflex (gpu/upscaler.cpp), any GeForce from the 900 series
//   AMD Anti-Lag 2   the Anti-Lag 2 SDK header (vendor/antilag2, MIT) into amdxc64.dll of the driver: RX 5000 and newer,
//                    Adrenalin 24.7.1 or later
//   Intel XeLL       libxell.dll beside the exe (Intel XeSS SDK): Arc
// Each holds the CPU at the start of a frame so the GPU's queue stays short (less input lag), and can hold the frame
// rate cap at that same wait in place of app::Pace (one pacer, frame_limiter = "auto"). Usage after the makers' SDK
// documentation, with Special K's Reflex and limiter as a reference for the call order (studied only, nothing copied).
// A frame generator with its own (DLSS-G's Reflex, XeSS-FG's XeLL) is driven through FrameGen instead.
#include "gpu/upscaler.h"  // first: windows.h without min and max

#include <cstdint>
#include <string>

struct IDXGISwapChain;

namespace gpu::low_latency {

enum class Mode : uint32_t { Off, On, Boost };
Mode ParseMode(const std::string& setting);  // "off", "on", "boost"

// after the device is made; the maker's technology is picked at the first Apply
void Init(ID3D12Device* device, uint32_t vendor);
void Shutdown();
// this frame's mode and frame rate cap (0 none): true when the driver's limiter holds the cap
bool Apply(Mode mode, uint32_t fps);
// the frame's start: the wait, then the simulation's start marker
void Sleep(uint32_t frame);
void Marker(FrameMarker m, uint32_t frame);
// FSR frame generation with Anti-Lag 2: the frame's main rendering submitted (before the present), and the swap
// chain told the context so FSR 3.1.1 and later mark generated frames for it
void EndOfFrameRendering();
void TagSwapChain(IDXGISwapChain* swap);
// what runs: "NVIDIA Reflex", "AMD Anti-Lag 2", "Intel XeLL", or "" for none on this graphics card
const char* Name();

}  // namespace gpu::low_latency
