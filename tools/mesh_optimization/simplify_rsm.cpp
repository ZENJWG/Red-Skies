// Endpoint-only edge collapse, with boundary/attribute-seam and original-vertex locks.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>
using V=std::array<double,3>;using F=std::array<uint32_t,3>;
V sub(V a,V b){return {a[0]-b[0],a[1]-b[1],a[2]-b[2]};}
V cross(V a,V b){return {a[1]*b[2]-a[2]*b[1],a[2]*b[0]-a[0]*b[2],a[0]*b[1]-a[1]*b[0]};}
double dot(V a,V b){return a[0]*b[0]+a[1]*b[1]+a[2]*b[2];}
struct Vert{V p{};std::array<double,10> q{};std::unordered_set<uint32_t> fs;unsigned ver=0;bool pin=false,dead=false;};
struct Tri{F f;V n;bool dead=false;};
uint64_t edge(uint32_t a,uint32_t b){if(a>b)std::swap(a,b);return uint64_t(a)<<32|b;}
struct C{double cost;uint32_t a,b,va,vb;bool operator<(const C&x)const{return cost>x.cost;}};
struct PK{std::array<uint32_t,3> p;bool operator==(const PK&)const=default;};struct PH{size_t operator()(const PK&k)const{return uint64_t(k.p[0])*0x9e3779b1u^uint64_t(k.p[1])*0x85ebca6bu^uint64_t(k.p[2])*0xc2b2ae35u;}};
std::vector<F> simplify(const std::vector<uint8_t>& bytes,float ratio){
 uint32_t base,nv,ni;std::memcpy(&base,bytes.data()+4,4);std::memcpy(&nv,bytes.data()+8,4);std::memcpy(&ni,bytes.data()+12,4);
 std::vector<Vert>v(nv);std::vector<Tri>t(ni/3);V lo{1e30,1e30,1e30},hi{-1e30,-1e30,-1e30};std::unordered_map<PK,uint32_t,PH>pos;
 for(uint32_t i=0;i<nv;i++){float p[3];std::memcpy(p,bytes.data()+16+16*i,12);for(int j=0;j<3;j++){v[i].p[j]=p[j];lo[j]=std::min(lo[j],double(p[j]));hi[j]=std::max(hi[j],double(p[j]));}v[i].pin=i<base;PK k;std::memcpy(k.p.data(),p,12);for(auto&u:k.p)if(u==0x80000000u)u=0;auto[it,fresh]=pos.emplace(k,i);if(!fresh)v[i].pin=v[it->second].pin=true;}
 double span2=std::max(dot(sub(hi,lo),sub(hi,lo)),1e-20);std::unordered_map<uint64_t,unsigned>es;size_t off=16+16*nv+4*(nv-base);
 for(uint32_t i=0;i<t.size();i++){auto&f=t[i].f;for(int j=0;j<3;j++){uint16_t a;std::memcpy(&a,bytes.data()+off+6*i+2*j,2);f[j]=a;v[a].fs.insert(i);}for(int j=0;j<3;j++)es[edge(f[j],f[(j+1)%3])]++;
 V n=cross(sub(v[f[1]].p,v[f[0]].p),sub(v[f[2]].p,v[f[0]].p));t[i].n=n;double len=std::sqrt(dot(n,n));if(len<1e-15){for(auto a:f)v[a].pin=true;continue;}for(auto&a:n)a/=len;double p[4]={n[0],n[1],n[2],-dot(n,v[f[0]].p)};for(auto a:f){int k=0;for(int j=0;j<4;j++)for(int l=j;l<4;l++)v[a].q[k++]+=p[j]*p[l];}}
 for(auto[e,c]:es)if(c!=2){v[e>>32].pin=true;v[uint32_t(e)].pin=true;}
 std::priority_queue<C>pq;auto push=[&](uint32_t a,uint32_t b){auto&x=v[a];auto&y=v[b];if(a==b||x.pin||x.dead||y.dead)return;double p[4]={y.p[0],y.p[1],y.p[2],1},q=0;int k=0;for(int j=0;j<4;j++)for(int l=j;l<4;l++){q+=(j==l?1:2)*(x.q[k]+y.q[k])*p[j]*p[l];k++;}q=std::max(0.,q)+.05*dot(sub(x.p,y.p),sub(x.p,y.p));if(q<=span2*.0002)pq.push({q,a,b,x.ver,y.ver});};
 for(auto[e,c]:es)if(c==2){push(e>>32,uint32_t(e));push(uint32_t(e),e>>32);}
 auto near=[&](uint32_t a){std::unordered_set<uint32_t>ns;for(auto i:v[a].fs)for(auto b:t[i].f)if(a!=b)ns.insert(b);return ns;};
 size_t left=t.size(),goal=std::max<size_t>(1,size_t(left*ratio));
 while(left>goal&&!pq.empty()){auto c=pq.top();pq.pop();auto a=c.a,b=c.b;auto&x=v[a];auto&y=v[b];if(x.dead||x.pin||y.dead||x.ver!=c.va||y.ver!=c.vb)continue;auto an=near(a),bn=near(b);if(!an.contains(b))continue;
 std::unordered_set<uint32_t>opp;unsigned shared=0;bool ok=true;for(auto i:x.fs){auto f=t[i].f;if(std::find(f.begin(),f.end(),b)!=f.end()){shared++;for(auto z:f)if(z!=a&&z!=b)opp.insert(z);continue;}for(auto&z:f)if(z==a)z=b;V n=cross(sub(v[f[1]].p,v[f[0]].p),sub(v[f[2]].p,v[f[0]].p));double nn=dot(n,n),oo=dot(t[i].n,t[i].n);if(nn<1e-22||oo<1e-22||dot(n,t[i].n)<.45*std::sqrt(nn*oo)){ok=false;break;}}
 if(!ok||shared!=2||opp.size()!=2)continue;unsigned common=0;for(auto z:an)if(bn.contains(z)){common++;if(!opp.contains(z)){ok=false;break;}}if(!ok||common!=2)continue;
 std::unordered_set<uint64_t>other;for(auto i:y.fs){auto f=t[i].f;if(std::find(f.begin(),f.end(),a)!=f.end())continue;uint32_t z[2],k=0;for(auto j:f)if(j!=b&&k<2)z[k++]=j;if(k==2)other.insert(edge(z[0],z[1]));}for(auto i:x.fs){auto f=t[i].f;if(std::find(f.begin(),f.end(),b)!=f.end())continue;uint32_t z[2],k=0;for(auto j:f)if(j!=a&&k<2)z[k++]=j;if(k==2&&other.contains(edge(z[0],z[1]))){ok=false;break;}}if(!ok)continue;
 auto af=x.fs;for(auto i:af){auto&tr=t[i];auto f=tr.f;if(std::find(f.begin(),f.end(),b)!=f.end()){tr.dead=true;left--;for(auto z:f)v[z].fs.erase(i);}else{for(auto&z:tr.f)if(z==a)z=b;y.fs.insert(i);}}x.fs.clear();x.dead=true;++x.ver;for(int j=0;j<10;j++)y.q[j]+=x.q[j];++y.ver;
 auto yn=near(b);for(auto z:yn)++v[z].ver;yn.insert(b);for(auto z:yn)for(auto w:near(z)){push(z,w);push(w,z);}}
 std::vector<F>out;out.reserve(left);for(auto&tr:t)if(!tr.dead)out.push_back(tr.f);return out;
}
int main(){std::ios::sync_with_stdio(false);std::cin.tie(nullptr);for(;;){uint32_t n;float ratio;if(!std::cin.read(reinterpret_cast<char*>(&n),4))break;if(!std::cin.read(reinterpret_cast<char*>(&ratio),4))return 1;std::vector<uint8_t>b(n);if(!std::cin.read(reinterpret_cast<char*>(b.data()),n))return 2;auto f=simplify(b,ratio);uint32_t count=f.size();std::cout.write(reinterpret_cast<char*>(&count),4);std::cout.write(reinterpret_cast<char*>(f.data()),count*sizeof(F));std::cout.flush();}}
