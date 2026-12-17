#pragma once
#include <algorithm>
#include <cmath>
namespace gpu::mesh_lod {
// Fail open for orthographic/invalid/near-plane-crossing boxes. WVP is row-major,
// clip coordinates are WVP * local vertex. No texture/transform identity assumptions.
inline bool Small(const float lo[3], const float hi[3], const float* m,
                  unsigned width, unsigned height, unsigned threshold) {
    if (!m || !width || !height || !threshold) return false;
    for (int i=0;i<16;++i) if (!std::isfinite(m[i])) return false;
    if (std::abs(m[12])+std::abs(m[13])+std::abs(m[14]) < 1e-7f) return false;
    float x0=1e30f,y0=1e30f,x1=-1e30f,y1=-1e30f;
    for (unsigned k=0;k<8;++k) {
        float v[3]={k&1?hi[0]:lo[0],k&2?hi[1]:lo[1],k&4?hi[2]:lo[2]};
        auto row=[&](int r){return m[4*r]*v[0]+m[4*r+1]*v[1]+m[4*r+2]*v[2]+m[4*r+3];};
        float w=row(3); if (!(w>1e-3f)) return false;
        float x=row(0)/w,y=row(1)/w;
        if (!std::isfinite(x)||!std::isfinite(y)) return false;
        x0=std::min(x0,x);x1=std::max(x1,x);y0=std::min(y0,y);y1=std::max(y1,y);
    }
    return std::max((x1-x0)*float(width)*.5f,(y1-y0)*float(height)*.5f)<float(threshold);
}
} // namespace gpu::mesh_lod
