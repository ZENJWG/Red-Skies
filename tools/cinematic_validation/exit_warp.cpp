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
int main() {
    ifstream input("sdk/runtime/gpu/d3d12.cpp");
    string source((istreambuf_iterator<char>(input)),{});
    auto begin=source.find("kExitHlsl = R\"(");
    assert(begin!=string::npos);
    begin=source.find('(',begin)+1;
    source=source.substr(begin,source.find(")\";",begin)-begin);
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
    ComPtr<ID3D11SamplerState> samp;
    check(dev->CreateSamplerState(&sd,&samp));
    ctx->PSSetSamplers(0,1,samp.GetAddressOf());
    D3D11_BUFFER_DESC bd{32,D3D11_USAGE_DEFAULT,D3D11_BIND_CONSTANT_BUFFER};
    ComPtr<ID3D11Buffer> cb;
    check(dev->CreateBuffer(&bd,nullptr,&cb));
    ctx->PSSetConstantBuffers(1,1,cb.GetAddressOf());
    D3D11_TEXTURE2D_DESC td{1,1,1,1,DXGI_FORMAT_B8G8R8A8_UNORM,{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET};
    struct Tex {ComPtr<ID3D11Texture2D> res;ComPtr<ID3D11ShaderResourceView> srv;ComPtr<ID3D11RenderTargetView> rtv;};
    Tex black,live,prior,mask,output;
    auto init=[&](Tex& t,float v){
        check(dev->CreateTexture2D(&td,nullptr,&t.res));
        check(dev->CreateShaderResourceView(t.res.Get(),nullptr,&t.srv));
        check(dev->CreateRenderTargetView(t.res.Get(),nullptr,&t.rtv));
        float c[4]={v,v,v,v};ctx->ClearRenderTargetView(t.rtv.Get(),c);
    };
    init(black,0);init(live,0.6f);init(prior,0);init(mask,0);init(output,0);
    td.Usage=D3D11_USAGE_STAGING;td.BindFlags=0;td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> read;
    check(dev->CreateTexture2D(&td,nullptr,&read));
    D3D11_VIEWPORT vp{0,0,1,1,0,1};ctx->RSSetViewports(1,&vp);
    auto pass=[&](const char* name,Tex& out,Tex& a,Tex& b,Tex* c,bool history){
        auto blob=compile(name,"ps_5_0");
        ComPtr<ID3D11PixelShader> ps;
        check(dev->CreatePixelShader(blob->GetBufferPointer(),blob->GetBufferSize(),nullptr,&ps));
        ctx->PSSetShader(ps.Get(),nullptr,0);
        float p[8]={0,0,1,1,0,float(history),1,1};
        ctx->UpdateSubresource(cb.Get(),0,nullptr,p,0,0);
        ctx->OMSetRenderTargets(1,out.rtv.GetAddressOf(),nullptr);
        ID3D11ShaderResourceView* src[3]={a.srv.Get(),b.srv.Get(),c?c->srv.Get():nullptr};
        ctx->PSSetShaderResources(0,3,src);ctx->Draw(3,0);
        ctx->OMSetRenderTargets(0,nullptr,nullptr);
        ID3D11ShaderResourceView* clear[3]={};ctx->PSSetShaderResources(0,3,clear);
    };
    auto pixel=[&](){
        ctx->CopyResource(read.Get(),output.res.Get());
        D3D11_MAPPED_SUBRESOURCE m{};check(ctx->Map(read.Get(),0,D3D11_MAP_READ,0,&m));
        int v=*(unsigned char*)m.pData;ctx->Unmap(read.Get(),0);return v;
    };
    pass("measure",mask,live,live,nullptr,false);
    pass("remember",prior,live,mask,nullptr,false);
    pass("measure",mask,black,black,nullptr,true);
    pass("remember",prior,black,mask,nullptr,true);
    pass("restore",output,black,mask,&prior,true);
    assert(pixel()==153);
    ctx->CopyResource(output.res.Get(),black.res.Get());
    pass("restore",output,black,mask,nullptr,false);
    assert(pixel()==0);
    pass("measure",mask,black,live,nullptr,false);
    pass("restore",output,live,mask,nullptr,false);
    assert(pixel()==153);
    ctx->CopyResource(output.res.Get(),black.res.Get());
    pass("measure",mask,live,black,nullptr,true);
    pass("restore",output,black,mask,&prior,true);
    assert(pixel()==0); // No write over the valid picture.
    puts("PASS: WARP blank handoff, dark history rejection, expiry, live recovery, normal frame passthrough");
}
