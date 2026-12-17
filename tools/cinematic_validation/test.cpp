#include "gpu/cinematic_transition.h"
#include <cassert>
#include <cmath>
#include <iostream>
using namespace gpu::cinematic;
static bool eq(float a,float b){return std::abs(a-b)<1e-5f;}
int main(){
 Fade f;
 assert(eq(f.Update(0),0));
 for(int i=1;i<=10;++i){float x=i/10.f;float y=f.Update(x);assert(y>=x-1e-5f);assert(eq(y,std::min(1.f,x*1.20f)));}
 for(int i=9;i>=0;--i)assert(eq(f.Update(i/10.f),i/10.f));
 assert(eq(f.Update(.2f),.24f));assert(eq(f.Update(.4f),.48f));assert(eq(f.Update(.3f),.36f));
 assert(eq(f.Update(.31f),.372f));assert(eq(f.Update(0),0));
 // The new entry is gentler than the previous 1.75x ramp; full black at 5/6 native opacity.
 Fade gentle; assert(eq(gentle.Update(.5f),.6f)); assert(eq(gentle.Update(5.f/6.f),1.f));
 assert(eq(gentle.Update(1.f),1.f)); assert(eq(gentle.Update(.9f),.9f));
 // At full opacity the pillarboxes enclose a full-height 4:3 frame, with
 // the original top/bottom bars inside it. The final width is aspect-dependent.
 assert(eq(SideFraction(16.f/9),.125f));
 assert(eq(SideFraction(16.f/10),1.f/12));
 assert(eq(SideFraction(21.f/9),3.f/14));
 assert(eq(SideFraction(32.f/9),.3125f));
 assert(eq(SideFraction(4.f/3),0)); assert(eq(SideFraction(1.f),0));
 assert(eq(SideFraction(0),0)); assert(eq(SideFraction(-1),0));
 assert(eq(SideFraction(INFINITY),0)); assert(eq(SideFraction(NAN),0));
 for (float aspect : {3413.f/1920, 16.f/9, 16.f/10, 21.f/9, 32.f/9, 8.f}) {
     const float side=SideFraction(aspect);
     assert(eq(aspect*(1.f-2.f*side),4.f/3));
 }


 // Native geometry-only transitions: opaque bars travel from the screen edges.
 EdgeTravel geometry;
 for(int i=1;i<=10;++i) {
     float progress=i/10.f;
     assert(eq(geometry.Update(.125f*progress,1,1),progress));
     assert(eq(AnimatedSideFraction(16.f/9,progress),.125f*progress));
 }
 for(int i=9;i>=0;--i) {
     float progress=i/10.f;
     assert(eq(geometry.Update(.125f*progress,1,1),progress));
 }
 // Alpha-only guest transitions also move, not just change opacity.
 Fade af; EdgeTravel alpha;
 for(int i=1;i<=10;++i) {
     float raw=i/10.f;
     float shown=af.Update(raw);
     assert(eq(alpha.Update(.125f,shown,raw),shown));
 }
 for(int i=9;i>=0;--i) {
     float raw=i/10.f;
     assert(eq(alpha.Update(.125f,af.Update(raw),raw),raw));
 }
 // Combined channels and interrupted entrance do not overshoot or snap to full width.
 EdgeTravel combined;
 assert(eq(combined.Update(.05f,.24f,.2f),.24f));
 assert(eq(combined.Update(.075f,.6f,.5f),.6f));
 assert(eq(combined.Update(.025f,.36f,.3f),.2f));
 assert(eq(AnimatedSideFraction(4.f/3,.6f),0));
 assert(eq(AnimatedSideFraction(21.f/9,0),0));
 assert(eq(AnimatedSideFraction(21.f/9,1),3.f/14));
 // A different held native bar height learns its target, but never learns a retreat.
 EdgeTravel atypical;
 float last=0;
 for(int i=0;i<48;++i) {
     float now=atypical.Update(.08f,1,1);
     assert(now>=last-1e-5f && now<=1.f);last=now;
 }
 assert(eq(last,1));
 for(int i=0;i<48;++i) assert(eq(atypical.Update(.04f,1,1),.5f));
 assert(eq(atypical.Update(0,1,1),0));
 assert(eq(atypical.reference,EdgeTravel::kNominalHeight));
 EdgeTravel taller; assert(eq(taller.Update(.16f,1,1),1));
 assert(eq(taller.Update(.08f,1,1),.5f));

 Transition t;
 assert(t.Opacity(0,0)==0);assert(!t.FinishFrame());
 assert(eq(t.Opacity(0,.2f),.24f));assert(eq(t.Opacity(1,.2f),.24f));assert(t.FinishFrame());
 t.Opacity(0,1);t.Opacity(1,1);t.travel[0].Update(.2f,1,1);assert(!t.FinishFrame());
 assert(t.FinishFrame());assert(eq(t.travel[0].reference,EdgeTravel::kNominalHeight));assert(!t.FinishFrame());assert(!t.FinishFrame());
 // Native bar state never acts as a temporal reset or disables FG.
 CameraHistory continuous;float cm[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,1,0};float cp[3]={0,0,0};
 assert(continuous.Observe(1,cm,cp));
 t.Opacity(0,.3f);t.Opacity(1,.3f);assert(t.FinishFrame());assert(!continuous.Observe(2,cm,cp));
 assert(t.FinishFrame());assert(!continuous.Observe(3,cm,cp));
 cp[0]=90;assert(continuous.Observe(4,cm,cp));
 CameraHistory c;float m[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,1,0};float eye[3]={0,0,0};
 assert(c.Observe(1,m,eye));eye[0]=1;assert(!c.Observe(2,m,eye));eye[0]=100;assert(c.Observe(3,m,eye));
 assert(!c.Observe(4,m,eye));m[0]=1.5f;assert(c.Observe(5,m,eye));assert(!c.Observe(6,m,eye));
 m[14]=-1;assert(c.Observe(7,m,eye));assert(c.Observe(9,m,eye));m[14]=0;assert(c.Observe(10,m,eye));
 std::cout << "PASS: edge-anchored travel for height-only, alpha-only and mixed transitions; held-height calibration; gentle 1.20x rising opacity; native falling opacity; interrupted transitions; 4:3 pillarbox widths (16:9, 16:10, 21:9, 32:9, native and invalid aspects); transparent draw rejection; bar transitions independent of camera reset; translation, rotation, projection and frame-gap history resets\n";
}
