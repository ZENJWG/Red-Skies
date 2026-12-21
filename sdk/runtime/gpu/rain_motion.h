#pragma once
#include <algorithm>
#include <cmath>

namespace gpu {
// In screen-height units the projected velocity of a drop at q and depth z
// is (lateral + forward*q)/z. Integrate the inverse mapping so a change of
// speed never translates the pattern by the entire elapsed game time.
struct RainMotion {
    struct Field { float x=0, y=0, scale=1, phase=0; };
    Field fields[6]{};
    unsigned generation[6]{};
    float velocity[3]{};
    float wind[3]{};  // the drops' drift (gpu/wind.h), units a second: they fall slanted, the way it blows
    bool active = false;

    void Update(const float* vp, const float* eye, const float* prev, float dt,
                float aspect, bool cut, float* p) {
        if (cut || !active) {
            const float w[3] = {wind[0], wind[1], wind[2]};
            *this = {};
            for (int i=0;i<3;++i) wind[i] = w[i];
            for (int i=1; i<6; i+=2) fields[i].phase = 0.5f;
            active = true;
        } else {
            const float weight = 1-std::exp(-dt*14);
            for (int i=0;i<3;++i)
                velocity[i] += ((eye[i]-prev[i])/dt-velocity[i])*weight;
        }
        // Rain falls along world -Y. The view rows also account for camera roll.
        const float inv = 1/std::max(1e-6f,std::sqrt(vp[12]*vp[12]+vp[13]*vp[13]+vp[14]*vp[14]));
        auto project = [&](int i) {
            return (vp[i]*(velocity[0]-wind[0])+vp[i+1]*(velocity[1]+13)+vp[i+2]*(velocity[2]-wind[2]))*inv;
        };
        float x = -0.5f*aspect*project(0), y = 0.5f*project(4), z = project(12);
        // Limit screen travel on boosts and fast free-camera moves without
        // changing the vanishing point or reversing the flow.
        float rate = 0.48f/std::sqrt(1+(x*x+y*y+z*z)/(80*80));
        p[24]=x*rate; p[25]=y*rate; p[26]=z*rate; p[27]=aspect;
        constexpr float depth[] = {6,18,45};
        constexpr float life[] = {0.20f,0.38f,0.62f};
        for (int i=0;i<6;++i) {
            auto& f = fields[i];
            int layer=i/2;
            float phase=f.phase+dt/life[layer];
            float elapsed=dt;
            if (phase>=1) {
                f={};
                generation[i]=(generation[i]+1)%251;
                phase-=1;
                elapsed=phase*life[layer];
            }
            f.phase=phase;
            const float step=elapsed/depth[layer];
            const float growth=std::exp(-p[26]*step);
            const float travel=f.scale*(std::abs(p[26])>0.001f ? -std::expm1(-p[26]*step)/p[26] : step);
            f.x-=p[24]*travel;
            f.y-=p[25]*travel;
            f.scale*=growth;
            // The two fields overlap. Restart only at zero opacity.
            float w=1-std::abs(2*phase-1);
            float* q=p+32+4*i;
            // Shift the hash grid only at a field restart so it never
            // repeats the same short loop during straight, steady flight.
            q[0]=f.x+float(generation[i])*0.37f;
            q[1]=f.y; q[2]=f.scale; q[3]=w*w*(3-2*w);
        }
    }
};
} // namespace gpu
