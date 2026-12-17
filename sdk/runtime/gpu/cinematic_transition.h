#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gpu::cinematic {
// The guest controls when the bars appear and disappear. Only the rising opacity is accelerated.
// On a normal (fully opaque) exit the native opacity is passed through exactly.
inline constexpr float kEntranceRate = 1.20f;
struct Fade {
    float previous = 0, shown = 0, release_scale = 1;
    bool releasing = false;
    float Update(float raw) {
        raw = std::clamp(raw, 0.0f, 1.0f);
        constexpr float eps = 0.0001f;
        if (raw <= eps) { *this = {}; return 0; }
        if (raw < previous - eps) {
            if (!releasing) release_scale = previous > eps ? shown / previous : 1.0f;
            releasing = true;
        } else if (raw > previous + eps) {
            releasing = false;
            shown = std::min(1.0f, shown + (raw - previous) * kEntranceRate);
        }
        if (releasing) shown = std::min(1.0f, raw * release_scale);
        previous = raw;
        return shown;
    }
};

// Center a full-height 4:3 frame inside the presented image. Native letterbox bars
// remain inside that frame. This is the final, fully extended width.
// Never add side bars at <= 4:3.
// This masks the widescreen camera's outer image; it does not change its projection.
inline float SideFraction(float aspect) {
    constexpr float kOriginalAspect = 4.0f / 3.0f;
    if (!std::isfinite(aspect) || aspect <= kOriginalAspect) return 0.0f;
    return 0.5f * (1.0f - kOriginalAspect / aspect);
}

// Native cinematics can animate the rectangle height, its alpha, or both.
// Follow both channels: opacity comes from Fade; coverage moves from the outer
// screen edge towards the final 4:3 boundary. A 16:9 letterbox within a 4:3
// guest frame has 1/8 of its height on each edge. Learn other held heights
// conservatively, never re-normalize a shrinking bar during the exit.
struct EdgeTravel {
    static constexpr float kNominalHeight = 0.125f;
    float reference = kNominalHeight, previous_height = 0;
    unsigned stable = 0;
    bool retreating = false;
    float Update(float native_height, float opacity, float raw_alpha) {
        if (!std::isfinite(native_height) || !std::isfinite(opacity) ||
            !std::isfinite(raw_alpha) || native_height <= 0 || raw_alpha <= 0) {
            *this = {}; return 0;
        }
        const float h = std::clamp(native_height, 0.0f, 0.45f);
        constexpr float eps = 0.0001f;
        if (h < previous_height-eps) { retreating=true; stable=0; }
        else if (h > previous_height+eps) { retreating=false; stable=0; }
        else if (stable < 8) ++stable;
        if (!retreating) {
            reference = std::max(reference,h);
            if (stable >= 8 && raw_alpha >= 0.999f) {
                // Ease toward an atypical held height, not a one-frame jump.
                reference += (h-reference)*0.25f;
                if (std::abs(reference-h)<eps) reference=h;
            }
        }
        previous_height=h;
        const float travel=std::min(std::clamp(opacity,0.0f,1.0f),
                                   std::clamp(h/std::max(reference,eps),0.0f,1.0f));
        return travel;
    }
};
inline float AnimatedSideFraction(float aspect, float progress) {
    return SideFraction(aspect)*std::clamp(progress,0.0f,1.0f);
}

struct Transition {
    Fade edge[2];
    EdgeTravel travel[2];
    unsigned seen = 0, previous = 0;
    float Opacity(unsigned side, float raw) {
        if (raw <= 0.0001f) return 0;  // transparent guest draws are not an active cutscene
        const unsigned bit = 1u << side;
        if (seen & bit) return edge[side].shown;
        seen |= bit;
        return edge[side].Update(raw);
    }
    // Called once before presentation, after all guest draws.
    bool FinishFrame() {
        const bool changed = (!!seen != !!previous);
        // Bar visibility is independent of camera history and FG eligibility.
        for (unsigned i=0; i<2; ++i) if (!(seen & (1u<<i))) { edge[i] = {}; travel[i] = {}; }
        previous = seen;
        seen = 0;
        return changed;
    }
};

// Detect abrupt changes in the *world* camera, including a FOV jump which position-only tests miss.
// Compare normalized projection rows (independent of viewport size and translations).
struct CameraHistory {
    float eye[3]{}, forward[3]{}, scale[2]{};
    uint64_t last = 0;
    bool valid = false;
    bool Observe(uint64_t frame, const float vp[16], const float pos[3]) {
        auto norm = [](const float* v) { return std::sqrt(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]); };
        const float len = norm(vp+12);
        if (!std::isfinite(len) || len < 1e-6f) { valid=false; return true; }
        float f[3], s[2]={norm(vp)/len,norm(vp+4)/len};
        for (int i=0;i<3;++i) {
            f[i]=vp[12+i]/len;
            if (!std::isfinite(pos[i]) || !std::isfinite(f[i])) { valid=false; return true; }
        }
        if (!std::isfinite(s[0]) || !std::isfinite(s[1]) || s[0]<1e-6f || s[1]<1e-6f) { valid=false; return true; }
        bool cut = !valid || frame != last+1;
        if (valid && frame == last+1) {
            float d2=0, dot=0;
            for(int i=0;i<3;++i) { const float d=pos[i]-eye[i]; d2+=d*d; dot+=f[i]*forward[i]; }
            cut = d2>40.0f*40.0f || dot<0.90f;
            for(int i=0;i<2;++i) cut |= std::max(s[i],scale[i]) > 1.25f*std::min(s[i],scale[i]);
        }
        for(int i=0;i<3;++i) eye[i]=pos[i],forward[i]=f[i];
        for(int i=0;i<2;++i) scale[i]=s[i];
        last=frame;valid=true;
        return cut;
    }
};
} // namespace gpu::cinematic
