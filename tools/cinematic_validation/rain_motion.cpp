#include "gpu/rain_motion.h"
#include <cassert>
#include <cstdio>
using gpu::RainMotion;
int main() {
    constexpr float aspect=16.f/9, dt=1.f/60;
    float vp[16]={1/aspect,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,1,0};
    float eye[3]{}, prev[3]{}, p[56]{};
    RainMotion motion;
    motion.Update(vp,eye,prev,dt,aspect,true,p);
    assert(p[24]==0 && p[25]>0 && p[26]==0);
    // Advance toward the horizon. A drop on the right moves right and one
    // on the left moves left, even with the camera moving between game ticks.
    for (int frame=0;frame<300;frame++) {
        prev[2]=eye[2]; if(frame%2==0) eye[2]+=2*dt*80;
        motion.Update(vp,eye,prev,dt,aspect,false,p);
        assert(p[24]+0.5f*p[26]>0 && p[24]-0.5f*p[26]<0);
        for(int i=0;i<3;i++) {
            assert(std::abs(p[35+i*8]+p[39+i*8]-1)<0.0001f);
            assert(p[34+i*8]>0 && p[38+i*8]>0);
        }
    }
    assert(p[25]-0.4f*p[26]<0 && p[25]+0.4f*p[26]>0);
    prev[2]=eye[2];
    motion.Update(vp,eye,prev,dt,aspect,true,p);
    assert(p[26]==0 && p[24]==0);
    eye[0]+=dt*70;
    motion.Update(vp,eye,prev,dt,aspect,false,p);
    assert(p[24]<0);
    vp[0]=0; vp[1]=1/aspect; vp[4]=-1; vp[5]=0;
    motion.Update(vp,eye,prev,dt,aspect,true,p);
    assert(p[24]<0 && p[25]==0);
    puts("PASS: stationary fall, forward expansion, turn, roll, cut and overlapping field continuity");
}
