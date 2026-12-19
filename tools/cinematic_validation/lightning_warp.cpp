#define NOMINMAX
// Windows regression test. Run from the project root with d3d11 and d3dcompiler.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <string>
using Microsoft::WRL::ComPtr;
using namespace std;
static void check(HRESULT hr) { if(FAILED(hr)) {printf("D3D failure %08lx\n",hr);abort();} }
#include "gpu/lightning.h"
int main() {
    gpu::Lightning strike;
    float eye[]={0,400,0}, forward[]={0,0,1};
    strike.Observe(0,1000,800);
    assert(strike.Advance(0,eye,forward,800));
    assert(strike.z==1000 && strike.energy==1);
    for (int i=0;i<60;++i) {
        strike.Observe(500,1000,900);
        assert(!strike.Advance(1.f/60,eye,forward,800));
        assert(strike.z==1000 && strike.x==0);
    }
    assert(strike.energy==0);
    strike.Advance(0,eye,forward,800);
    strike.Observe(0,0,0);
    assert(strike.Advance(0,eye,forward,800) && strike.z>0);

    ifstream input("sdk/runtime/gpu/post_fx.cpp");
    string source((istreambuf_iterator<char>(input)),{});
    auto begin=source.find("kPostHlsl = R\"(");
    assert(begin!=string::npos);
    begin=source.find('(',begin)+1;
    source=source.substr(begin,source.find(")\";",begin)-begin);
    for (size_t at; (at=source.find(")\" R\"("))!=string::npos;) source.erase(at,6);
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&ctx));
    auto compile=[&](const char* name,const char* target){
        ComPtr<ID3DBlob> code,err;
        auto hr=D3DCompile(source.data(),source.size(),nullptr,nullptr,nullptr,name,target,0,0,&code,&err);
        if(err) printf("%s\n",(char*)err->GetBufferPointer());
        check(hr);
        return code;
    };
    auto code=compile("vs","vs_5_0");
    ComPtr<ID3D11VertexShader> vs;
    check(dev->CreateVertexShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&vs));
    ctx->VSSetShader(vs.Get(),nullptr,0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D11_SAMPLER_DESC sd{};
    sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.ComparisonFunc=D3D11_COMPARISON_ALWAYS;
    auto blob=compile("pslightning","ps_5_0");
    ComPtr<ID3D11PixelShader> ps;
    check(dev->CreatePixelShader(blob->GetBufferPointer(),blob->GetBufferSize(),nullptr,&ps));
    ctx->PSSetShader(ps.Get(),nullptr,0);
    D3D11_BUFFER_DESC bd{256,D3D11_USAGE_DEFAULT,D3D11_BIND_CONSTANT_BUFFER};
    ComPtr<ID3D11Buffer> cb;
    check(dev->CreateBuffer(&bd,nullptr,&cb));
    ctx->PSSetConstantBuffers(1,1,cb.GetAddressOf());
    constexpr int N=256;
    D3D11_TEXTURE2D_DESC td{N,N,1,1,DXGI_FORMAT_R8G8B8A8_UNORM,{1,0},D3D11_USAGE_DEFAULT,
        D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET};
    ComPtr<ID3D11Texture2D> images[3], read;
    ComPtr<ID3D11RenderTargetView> targets[3];
    ComPtr<ID3D11ShaderResourceView> views[3];
    for(int i=0;i<3;i++) {
        check(dev->CreateTexture2D(&td,nullptr,&images[i]));
        check(dev->CreateRenderTargetView(images[i].Get(),nullptr,&targets[i]));
        check(dev->CreateShaderResourceView(images[i].Get(),nullptr,&views[i]));
    }
    td.Usage=D3D11_USAGE_STAGING; td.BindFlags=0; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    check(dev->CreateTexture2D(&td,nullptr,&read));
    D3D11_VIEWPORT vp{0,0,N,N,0,1};
    ctx->RSSetViewports(1,&vp);
    float base[]={0.1f,0.1f,0.1f,1};
    ctx->ClearRenderTargetView(targets[0].Get(),base);
    ctx->OMSetRenderTargets(1,targets[2].GetAddressOf(),nullptr);
    auto render=[&](float depth, float age, float power) {
        float p[64]={100,0,0,0, 0,100,-400,400, 0,0,0,100, 0,0,-1,1,
                     0,400,0,power, 1.f/N,1.f/N,1,1, 0,800,1000,age, 0,1,223};
        ctx->UpdateSubresource(cb.Get(),0,nullptr,p,0,0);
        float d[]={depth,0,0,1};
        ctx->ClearRenderTargetView(targets[1].Get(),d);
        ID3D11ShaderResourceView* src[]={views[0].Get(),views[1].Get()};
        ctx->PSSetShaderResources(0,2,src);
        ctx->Draw(3,0);
        ID3D11ShaderResourceView* clear[2]={};
        ctx->PSSetShaderResources(0,2,clear);
        ctx->CopyResource(read.Get(),images[2].Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        check(ctx->Map(read.Get(),0,D3D11_MAP_READ,0,&m));
        int peak=0,lit=0;
        for(int y=0;y<N;y++) for(int x=0;x<N;x++) {
            int blue=((unsigned char*)m.pData)[m.RowPitch*y+x*4+2];
            peak=std::max(peak,blue);
            lit+=blue>200;
        }
        ctx->Unmap(read.Get(),0);
        printf("depth %.2f age %.2f peak %d bright pixels %d\n",depth,age,peak,lit);
        return peak;
    };
    assert(render(0,0,1)==255);
    int surface=render(0.8f,0,1);
    assert(surface>30 && surface<150);
    assert(render(0,0.42f,0.003f)<80);
    puts("PASS: timing, anchor, single trigger, visible arc, occlusion, surface light, decay");
}
