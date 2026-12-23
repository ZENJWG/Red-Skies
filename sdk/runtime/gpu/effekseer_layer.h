#pragma once
// Effekseer effects over the modern particle system (particle_system "modern", effekseer_effects): an effect file
// for a family, effects\<family>.efkefc beside the game (smoke, fire, explosion, dust, mist, water, spark, tracer,
// glow, electric, shockwave, debris, ember), is played where the game's effects of that family are, in place of
// the GPU particles' own. Built with Effekseer 1.8 when build.bat could fetch it (XBE_HAVE_EFFEKSEER); without it
// Create gives nothing and the GPU particles draw every family.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <d3d12.h>

namespace gpu::effekseer {

// built with Effekseer
bool Available();

// where an effect playing is and how far it reaches (the motion pass, D3D12Backend::EffectsMotion: its pixels moved
// as the effect at its depth, not as the scene behind it)
struct Spot {
    float pos[3];
    float radius;
};

class Layer {
public:
    // rt and ds: the formats it draws into (ds unknown: no depth test); frames: the frames in flight
    static std::unique_ptr<Layer> Create(ID3D12Device* dev, ID3D12CommandQueue* queue, DXGI_FORMAT rt, DXGI_FORMAT ds,
                                         int frames, const std::string& dir);
    virtual ~Layer() = default;
    // an effect file was found for this family (particle_effects.h Family)
    virtual bool Has(uint8_t family) const = 0;
    // an effect of the family at pos, about size units across (throttled: one a family in a few units and frames).
    // variant: kInAir its own file, kOnGround <family>_ground.efkefc, kOnWater <family>_water.efkefc where found
    // (a shock ring's), else its own
    static constexpr uint8_t kInAir = 0, kOnGround = 1, kOnWater = 2;
    virtual void Spawn(uint8_t family, const float pos[3], float size, uint8_t variant = kInAir) = 0;
    // the scene behind the effects for the next Draw: background, a copy of the frame (its distortion, the heat haze
    // and shock rings bend it), and depth, the scene's depth as R32_FLOAT, reversed (its soft particles fade into
    // the world). Both in D3D12_RESOURCE_STATE_COMMON and simultaneous access: Effekseer moves them to what it reads
    // them as, and they fall back to COMMON when the command list has run. Either may be null
    virtual void SetScene(ID3D12Resource* background, ID3D12Resource* depth) = 0;
    // advanced by dt seconds and drawn on cl into the bound targets; view and proj as column vector matrices (rows
    // in memory, as the renderer keeps them), proj's depth reversed
    virtual void Draw(ID3D12GraphicsCommandList* cl, const float view[16], const float proj[16], float dt) = 0;
    // effects playing
    virtual uint32_t Live() const = 0;
    // the effects playing as of the last Draw: the space each fills
    virtual void Spots(std::vector<Spot>& out) const = 0;
    // stop every effect (a new level)
    virtual void Clear() = 0;
};

}  // namespace gpu::effekseer
