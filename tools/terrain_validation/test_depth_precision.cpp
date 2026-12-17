#include "gpu/depth_precision.h"
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

using namespace gpu::depth_precision;
using Vec = std::array<double, 4>;
Vec mul(const float* m, const Vec& v) {
    Vec o{};
    for (int r=0; r<4; ++r) for (int c=0; c<4; ++c) o[r] += double(m[r*4+c])*v[c];
    return o;
}
// CPU float arithmetic analogue of HLSL matrix multiplication.
Vec mul_f(const float* m, const Vec& v) {
    Vec o{};
    for (int r=0; r<4; ++r) {
        float sum=0;
        for (int c=0; c<4; ++c) sum += m[r*4+c]*float(v[c]);
        o[r]=sum;
    }
    return o;
}
int main() {
    const float jx=0.00031f, jy=-0.00027f;
    for (float far : {5000.f, 25000.f, 100000.f}) {
        const float near=0.5f, a=far/(far-near), b=-near*a;
        // D3D left-handed finite perspective with a translated camera.
        const float ex=1300.f, ey=50.f, ez=-1700.f;
        const float vp[16]={1.2f,0,0,-1.2f*ex, 0,1.9f,0,-1.9f*ey,
                            0,0,a,b-a*ez, 0,0,1,-ez};
        float inv[16], jittered[16], relative[16];
        const float eye[3]={ex,ey,ez};
        assert(InvertRelativeReversedProjection(vp,jx,jy,eye,relative));
        assert(InvertReversedProjection(vp,jx,jy,inv));
        JitterProjection(vp,jx,jy,jittered);
        float stationary[16], moved[16], previous[16];
        assert(Reprojection(vp,vp,stationary));
        for (int k=0;k<16;++k) previous[k]=vp[k];
        previous[3] += 1.2f * 2.0f; // previous camera two world units to the left
        assert(Reprojection(vp,previous,moved));
        // A translated mesh at the local origin. Rounding the WVP first
        // changes its apparent distance even with an exact inverse.
        float worldRows[4][4]={{1,0,0,ex},{0,1,0,ey},{0,0,1,1537.25f},{0,0,0,1}};
        float rows[4][4]{}, row[4];
        for (int r=0;r<4;++r) for (int c=0;c<4;++c)
            for (int k=0;k<4;++k) rows[r][c]+=vp[4*r+k]*worldRows[k][c];
        assert(MeshDepthRow(vp,worldRows,rows,row));
        double distance=rows[3][3];
        auto error=[&](float wz) {
            Vec pos=mul_f(relative,{jx,jy,wz/rows[3][3],1});
            return std::abs(pos[2]/pos[3]-distance);
        };
        double before=error(rows[3][3]-rows[2][3]), after=error(row[3]);
        printf("Mesh depth error before %.6f after %.6f units\n",before,after);
        assert(after<0.002 && after<before);
        rows[2][3]+=1;
        assert(!MeshDepthRow(vp,worldRows,rows,row));
        rows[2][3]=std::numeric_limits<float>::quiet_NaN();
        assert(!MeshDepthRow(vp,worldRows,rows,row));
        double worst=0;
        for (double z : {10., 100., 1000., double(far)*0.8, double(far)*0.98}) {
            Vec world={ex+z*0.2,ey-z*0.1,ez+z,1};
            Vec clip=mul(vp,world);
            Vec ndc={clip[0]/clip[3]+jx,clip[1]/clip[3]+jy,(clip[3]-clip[2])/clip[3],1};
            Vec restored=mul_f(inv,ndc), local=mul_f(relative,ndc);
            for (int k=0;k<3;++k) {
                double err=std::abs(restored[k]/restored[3]-world[k]);
                worst=std::max(worst,err);
                assert(err < 0.025 + z*2e-6);
                assert(std::abs(local[k]/local[3]-(world[k]-eye[k])) < 0.025+z*2e-6);
            }
            Vec raw={ndc[0]-jx,ndc[1]-jy,ndc[2],1};
            Vec same=mul_f(stationary,raw), mv=mul_f(moved,raw), reference=mul(previous,world);
            assert(std::abs(same[0]/same[3]-raw[0]) < 1e-6);
            assert(std::abs(same[1]/same[3]-raw[1]) < 1e-6);
            assert(std::abs(mv[0]/mv[3]-reference[0]/reference[3]) < 1e-6);
            assert(std::abs(mv[1]/mv[3]-reference[1]/reference[3]) < 1e-6);
            Vec jc=mul(jittered,world);
            assert(std::abs(jc[0]/jc[3]-ndc[0]) < 2e-5);
            assert(std::abs(jc[1]/jc[3]-ndc[1]) < 2e-5);
        }
        printf("far %.0f: jittered reverse projection max reconstruction error %.6f world units\n",far,worst);
    }
    // Close depths collapse under float 1-d but remain distinct in reversed float.
    const float d1=0.000013f, d2=0.000013001f;
    assert(d1!=d2 && 1.0f-d1==1.0f-d2);
    float invalid[16]{}; float out[16]{};
    assert(!InvertReversedProjection(invalid,0,0,out));
    invalid[0]=std::numeric_limits<float>::quiet_NaN();
    assert(!InvertReversedProjection(invalid,0,0,out));
    const float eye[3]={0,0,0};
    assert(!InvertRelativeReversedProjection(invalid,0,0,eye,out));
    puts("PASS: reversed-depth precision, temporal jitter, motion reprojection and invalid-projection handling");
}
