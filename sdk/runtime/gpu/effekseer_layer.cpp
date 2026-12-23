// Effekseer effects over the modern particle system (effekseer_layer.h)
#include "gpu/effekseer_layer.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <vector>

#include "gpu/particle_effects.h"
#include "core/log.h"

#if defined(XBE_HAVE_EFFEKSEER)
#include <Effekseer.h>
#include <EffekseerRendererDX12.h>
#endif

namespace gpu::effekseer {

#if defined(XBE_HAVE_EFFEKSEER)

bool Available() { return true; }

namespace {

// ours (column vectors, rows in memory) to Effekseer's (row vectors)
::Effekseer::Matrix44 ToEfk(const float m[16]) {
    ::Effekseer::Matrix44 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) r.Values[i][j] = m[j * 4 + i];
    return r;
}

class EfkLayer final : public Layer {
public:
    bool Init(ID3D12Device* dev, ID3D12CommandQueue* queue, DXGI_FORMAT rt, DXGI_FORMAT ds, int frames,
              const std::string& dir) {
        DXGI_FORMAT fmts[1] = {rt};
        renderer_ = EffekseerRendererDX12::Create(dev, queue, frames, fmts, 1, ds, true, 16000);
        if (!renderer_) return false;
        pool_ = EffekseerRenderer::CreateSingleFrameMemoryPool(renderer_->GetGraphicsDevice());
        list_ = EffekseerRenderer::CreateCommandList(renderer_->GetGraphicsDevice(), pool_);
        if (!pool_ || !list_) return false;
        manager_ = ::Effekseer::Manager::Create(8000);
        if (!manager_) return false;
        manager_->SetCoordinateSystem(::Effekseer::CoordinateSystem::LH);
        manager_->SetSpriteRenderer(renderer_->CreateSpriteRenderer());
        manager_->SetRibbonRenderer(renderer_->CreateRibbonRenderer());
        manager_->SetRingRenderer(renderer_->CreateRingRenderer());
        manager_->SetTrackRenderer(renderer_->CreateTrackRenderer());
        manager_->SetModelRenderer(renderer_->CreateModelRenderer());
        manager_->SetTextureLoader(renderer_->CreateTextureLoader());
        manager_->SetModelLoader(renderer_->CreateModelLoader());
        manager_->SetMaterialLoader(renderer_->CreateMaterialLoader());
        manager_->SetCurveLoader(::Effekseer::MakeRefPtr<::Effekseer::CurveLoader>());
        manager_->SetGpuParticleFactory(renderer_->CreateGpuParticleFactory());
        manager_->SetGpuParticleSystem(renderer_->CreateGpuParticleSystem());
        // an effect a family: effects\<family>.efkefc, or effects\<family>\<family>.efkefc with its textures beside it
        // (how build.bat installs the game's own, made in effects\src)
        uint32_t found = 0;
        for (uint8_t f = 1; f < uint8_t(particles::Family::Count); f++) {
            const std::filesystem::path root(std::u8string(dir.begin(), dir.end()));
            const std::string file = std::string(particles::FamilyName(particles::Family(f))) + ".efkefc";
            std::error_code ec;
            std::filesystem::path p = root / file;
            if (!std::filesystem::exists(p, ec)) p = root / particles::FamilyName(particles::Family(f)) / file;
            if (!std::filesystem::exists(p, ec)) continue;
            const std::u8string shown = p.u8string();
            const std::string name(shown.begin(), shown.end());
            effects_[f] = ::Effekseer::Effect::Create(manager_, p.u16string().c_str());
            if (effects_[f]) {
                found++;
                // its pictures: one that did not load is drawn as Effekseer's stand-in, a white square
                const int32_t images = effects_[f]->GetColorImageCount();
                int32_t missing = 0;
                for (int32_t i = 0; i < images; i++) {
                    if (effects_[f]->GetColorImage(i)) continue;
                    missing++;
                    const char16_t* rel = effects_[f]->GetColorImagePath(i);
                    const std::u8string shown_rel = rel ? std::filesystem::path(rel).u8string() : std::u8string(u8"?");
                    LOGW("effekseer: %s: its texture %s did not load (drawn as white squares)", name.c_str(),
                         std::string(shown_rel.begin(), shown_rel.end()).c_str());
                }
                LOGR("effekseer: %s plays for the game's %s effects (%d of %d textures loaded)", name.c_str(),
                     particles::FamilyName(particles::Family(f)), images - missing, images);
            } else {
                LOGW("effekseer: %s did not load", name.c_str());
                continue;
            }
            // its variants on the ground and on the sea: effects\<family>_ground.efkefc, or in a folder of that name
            // or the family's
            static const char* const kSuffix[3] = {"", "_ground", "_water"};
            for (uint8_t v = 1; v < 3; v++) {
                const std::string stem = std::string(particles::FamilyName(particles::Family(f))) + kSuffix[v];
                std::filesystem::path q = root / (stem + ".efkefc");
                if (!std::filesystem::exists(q, ec)) q = root / stem / (stem + ".efkefc");
                if (!std::filesystem::exists(q, ec)) q = root / particles::FamilyName(particles::Family(f)) / (stem + ".efkefc");
                if (!std::filesystem::exists(q, ec)) continue;
                variants_[f][v] = ::Effekseer::Effect::Create(manager_, q.u16string().c_str());
                const std::u8string vs = q.u8string();
                if (variants_[f][v]) LOGR("effekseer: %s plays for them %s", std::string(vs.begin(), vs.end()).c_str(),
                                          v == 1 ? "on the ground" : "on the sea");
                else LOGW("effekseer: %s did not load", std::string(vs.begin(), vs.end()).c_str());
            }
        }
        LOGR("effekseer: ready (Effekseer 1.8, %u effect files in %s)", found, dir.c_str());
        return true;
    }

    bool Has(uint8_t family) const override { return family < kFamilies && effects_[family] != nullptr; }

    void Spawn(uint8_t family, const float pos[3], float size, uint8_t variant) override {
        if (!Has(family)) return;
        if (variant > kOnWater) variant = kInAir;
        // one a family in a cell of a few units, a few frames apart: a game emitter's every particle is not an effect
        const float cell = std::max(size, 4.0f);
        const int64_t key = (int64_t(std::floor(pos[0] / cell)) * 73856093) ^ (int64_t(std::floor(pos[1] / cell)) * 19349663) ^
                            (int64_t(std::floor(pos[2] / cell)) * 83492791) ^ (int64_t(family) << 56) ^ (int64_t(variant) << 52);
        for (const Recent& r : recent_)
            if (r.key == key && frame_ - r.frame < 20) return;
        // an explosion or a shock ring plays once (its whole life, seconds long) where the game shows one: not again
        // each few frames the game's still draws it, nor a cell over as it grows
        const bool once = family == uint8_t(particles::Family::Explosion) || family == uint8_t(particles::Family::Shockwave);
        if (once) {
            for (const Shot& r : shots_) {
                if (r.family != family || frame_ - r.frame >= kOnceFrames) continue;
                const float dx = pos[0] - r.pos[0], dy = pos[1] - r.pos[1], dz = pos[2] - r.pos[2];
                const float reach = std::max(size, r.size) * 0.75f;
                if (dx * dx + dy * dy + dz * dz < reach * reach) return;
            }
            std::erase_if(shots_, [&](const Shot& r) { return frame_ - r.frame >= kOnceFrames; });
            if (shots_.size() < 256) shots_.push_back({{pos[0], pos[1], pos[2]}, size, family, frame_});
        }
        if (recent_.size() >= 256) recent_.erase(recent_.begin());
        recent_.push_back({key, frame_});
        const ::Effekseer::EffectRef& fx = variant && variants_[family][variant] ? variants_[family][variant] : effects_[family];
        ::Effekseer::Handle h = manager_->Play(fx, pos[0], pos[1], pos[2]);
        // (an explosion no larger than a big one's: a blimp's blast, its draws tens of units across, had grown the
        // effect's fireball to cover half the screen)
        const float s = std::clamp(size / 4.0f, 0.25f, once ? 5.0f : 16.0f);
        manager_->SetScale(h, s, s, s);
        playing_.push_back({h, frame_});
        if (alive_.size() < 512) alive_.push_back({h, family, s});
    }

    void SetScene(ID3D12Resource* background, ID3D12Resource* depth) override {
        // wrapped anew each time: Effekseer takes a wrapped texture to be in COMMON, as these are when handed over
        const ::Effekseer::Backend::GraphicsDeviceRef device = renderer_->GetGraphicsDevice();
        background_ = background ? EffekseerRendererDX12::CreateTexture(device, background) : nullptr;
        depth_ = depth ? EffekseerRendererDX12::CreateTexture(device, depth) : nullptr;
    }

    void Draw(ID3D12GraphicsCommandList* cl, const float view[16], const float proj[16], float dt) override {
        frame_++;
        time_ += dt;
        // an effect stops making particles a second after it started (the game's effect plays it again while it lasts):
        // an endless one (a fire, a flame) would pile up otherwise; what it made fades out as authored
        std::erase_if(playing_, [&](const Playing& e) {
            if (!manager_->Exists(e.handle)) return true;
            if (frame_ - e.frame < kGenerateFrames) return false;
            manager_->StopRoot(e.handle);
            return true;
        });
        std::erase_if(alive_, [&](const Alive& a) { return !manager_->Exists(a.handle); });
        ::Effekseer::Manager::UpdateParameter up;
        up.DeltaFrame = std::clamp(dt * 60.0f, 0.0f, 6.0f);
        manager_->Update(up);
        pool_->NewFrame();
        EffekseerRendererDX12::BeginCommandList(list_, cl);
        renderer_->SetCommandList(list_);
        renderer_->SetProjectionMatrix(ToEfk(proj));
        renderer_->SetCameraMatrix(ToEfk(view));
        renderer_->SetTime(time_);
        // an explosion faded out as the camera flies into it: its fire added over the whole screen from inside it. A
        // shock ring hidden with no scene behind it to bend (its refraction drew a black disc)
        const ::Effekseer::Vector3D cam = renderer_->GetCameraPosition();
        for (const Alive& a : alive_)
            if (a.family == uint8_t(particles::Family::Shockwave)) manager_->SetShown(a.handle, background_ != nullptr);
        for (const Alive& a : alive_) {
            if (a.family != uint8_t(particles::Family::Explosion)) continue;
            const ::Effekseer::Vector3D p = manager_->GetLocation(a.handle);
            const float dx = p.X - cam.X, dy = p.Y + 0.8f * a.scale - cam.Y, dz = p.Z - cam.Z;
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz), r = 3.6f * a.scale;
            const float t = std::clamp((d - r * 0.35f) / (r * 0.75f), 0.0f, 1.0f);
            manager_->SetAllColor(a.handle, ::Effekseer::Color(255, 255, 255, uint8_t(255.0f * t * t * (3 - 2 * t) + 0.5f)));
        }
        renderer_->SetBackground(background_);
        // the depth as stored (reversed, as the projection given: no rescale), made linear by that projection
        EffekseerRenderer::DepthReconstructionParameter rp;
        const ::Effekseer::Matrix44 pm = renderer_->GetProjectionMatrix();
        rp.DepthBufferScale = 1.0f;
        rp.DepthBufferOffset = 0.0f;
        rp.ProjectionMatrix33 = pm.Values[2][2];
        rp.ProjectionMatrix34 = pm.Values[2][3];
        rp.ProjectionMatrix43 = pm.Values[3][2];
        rp.ProjectionMatrix44 = pm.Values[3][3];
        renderer_->SetDepth(depth_, rp);
        renderer_->BeginRendering();
        ::Effekseer::Manager::DrawParameter dp;
        dp.ViewProjectionMatrix = renderer_->GetCameraProjectionMatrix();
        manager_->Draw(dp);
        renderer_->EndRendering();
        // handed over for this draw only: a later frame wraps its own
        renderer_->SetBackground(nullptr);
        renderer_->SetDepth(nullptr, rp);
        background_.Reset();
        depth_.Reset();
        renderer_->SetCommandList(nullptr);
        EffekseerRendererDX12::EndCommandList(list_);
    }

    uint32_t Live() const override { return uint32_t(std::max(manager_->GetTotalInstanceCount(), 0)); }

    // each effect's place and the space its particles fill, from how make_effects.py authors them (in its scale's
    // units): an explosion's smoke thrown out and rising a little, a fire's smoke rising well above it, a shock ring
    // at its widest, an arc's sparks close round it
    void Spots(std::vector<Spot>& out) const override {
        out.clear();
        for (const Alive& a : alive_) {
            const ::Effekseer::Vector3D p = manager_->GetLocation(a.handle);
            float up = 0, reach = 1;
            switch (particles::Family(a.family)) {
            case particles::Family::Explosion: up = 0.8f, reach = 3.6f; break;
            case particles::Family::Fire: up = 2.4f, reach = 3.0f; break;
            case particles::Family::Shockwave: reach = 2.4f; break;
            default: reach = 1.2f; break;
            }
            out.push_back({{p.X, p.Y + up * a.scale, p.Z}, reach * a.scale});
        }
    }

    void Clear() override {
        manager_->StopAllEffects();
        recent_.clear();
        shots_.clear();
        playing_.clear();
        alive_.clear();
    }

private:
    static constexpr uint8_t kFamilies = uint8_t(particles::Family::Count);
    static constexpr uint64_t kGenerateFrames = 60;
    static constexpr uint64_t kOnceFrames = 150;
    struct Recent {
        int64_t key;
        uint64_t frame;
    };
    struct Shot {
        float pos[3];
        float size;
        uint8_t family;
        uint64_t frame;
    };
    struct Playing {
        ::Effekseer::Handle handle;
        uint64_t frame;
    };
    // every effect still showing anything (Playing's stop making particles after a second; these live on as they fade)
    struct Alive {
        ::Effekseer::Handle handle;
        uint8_t family;
        float scale;
    };
    EffekseerRenderer::RendererRef renderer_;
    Effekseer::RefPtr<EffekseerRenderer::SingleFrameMemoryPool> pool_;
    Effekseer::RefPtr<EffekseerRenderer::CommandList> list_;
    ::Effekseer::ManagerRef manager_;
    ::Effekseer::EffectRef effects_[kFamilies];
    ::Effekseer::EffectRef variants_[kFamilies][3];  // [1] on the ground, [2] on the sea (none: effects_)
    std::vector<Recent> recent_;
    std::vector<Shot> shots_;
    std::vector<Playing> playing_;
    std::vector<Alive> alive_;
    ::Effekseer::Backend::TextureRef background_, depth_;
    uint64_t frame_ = 0;
    float time_ = 0;
};

}  // namespace

std::unique_ptr<Layer> Layer::Create(ID3D12Device* dev, ID3D12CommandQueue* queue, DXGI_FORMAT rt, DXGI_FORMAT ds,
                                     int frames, const std::string& dir) {
    auto layer = std::make_unique<EfkLayer>();
    if (!layer->Init(dev, queue, rt, ds, frames, dir)) {
        LOGW("effekseer: its DX12 renderer could not start: the GPU particles draw every effect");
        return nullptr;
    }
    return layer;
}

#else

bool Available() { return false; }

std::unique_ptr<Layer> Layer::Create(ID3D12Device*, ID3D12CommandQueue*, DXGI_FORMAT, DXGI_FORMAT, int,
                                     const std::string&) {
    return nullptr;
}

#endif

}  // namespace gpu::effekseer
