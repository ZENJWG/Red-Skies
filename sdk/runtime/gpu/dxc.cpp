#include "gpu/dxc.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <cstring>
#include <mutex>
#include <semaphore>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/log.h"

using Microsoft::WRL::ComPtr;

namespace gpu::dxc {

namespace {

struct State {
    std::once_flag once;
    bool ok = false;
    std::string version;
    DxcCreateInstanceProc create = nullptr;
    std::mutex lock;  // IDxcCompiler3 is used from one thread at a time
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
} g;

// beside the exe first, so a release's copies win over anything on the path
HMODULE LoadBeside(const wchar_t* name) {
    std::filesystem::path p = app::ExeDir() / name;
    HMODULE m = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    return m ? m : LoadLibraryW(name);
}

void Load() {
    // dxil.dll signs the DXIL; dxcompiler.dll looks for it by name, so loading it first by full path is enough
    HMODULE dxil = LoadBeside(L"dxil.dll");
    HMODULE dxc = LoadBeside(L"dxcompiler.dll");
    if (!dxc || !dxil) {
        LOGR("shaders: DXC not found (dxcompiler.dll %s, dxil.dll %s), using FXC", dxc ? "ok" : "missing",
             dxil ? "ok" : "missing");
        return;
    }
    auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dxc, "DxcCreateInstance"));
    if (!create || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&g.utils))) ||
        FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&g.compiler)))) {
        LOGE("shaders: dxcompiler.dll did not start, using FXC");
        g.utils.Reset();
        g.compiler.Reset();
        return;
    }
    ComPtr<IDxcVersionInfo> vi;
    if (SUCCEEDED(g.compiler.As(&vi))) {
        UINT32 major = 0, minor = 0;
        vi->GetVersion(&major, &minor);
        g.version = std::to_string(major) + "." + std::to_string(minor);
        ComPtr<IDxcVersionInfo2> vi2;
        char* commit = nullptr;
        UINT32 commits = 0;
        if (SUCCEEDED(vi.As(&vi2)) && SUCCEEDED(vi2->GetCommitInfo(&commits, &commit)) && commit) {
            g.version += std::string(" (") + commit + ")";
            CoTaskMemFree(commit);
        }
    }
    g.create = create;
    g.ok = true;
    LOGR("shaders: DXC %s", g.version.c_str());
}

std::wstring Wide(const char* s) { return std::wstring(s, s + std::strlen(s)); }

// the container's 16 byte digest after "DXBC" is zero when nothing signed it
bool Signed(const void* code, size_t size) {
    if (size < 20) return false;
    const uint8_t* p = static_cast<const uint8_t*>(code);
    for (int i = 4; i < 20; i++)
        if (p[i]) return true;
    return false;
}

}  // namespace

bool Available() {
    std::call_once(g.once, Load);
    return g.ok;
}

const std::string& Version() { return g.version; }

ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile, std::string& err, bool worker) {
    if (!Available()) {
        err = "DXC not loaded";
        return nullptr;
    }
    std::wstring e = Wide(entry), t = Wide(profile);
    std::vector<LPCWSTR> args = {L"-E", e.c_str(), L"-T", t.c_str(),
                                 L"-HV", L"2018",  // FXC's language: vector && || and ?: work per component
                                 L"-O1",           // what the renderer asked FXC for (D3DCOMPILE_OPTIMIZATION_LEVEL1)
                                 L"-Qstrip_debug", L"-Qstrip_reflect"};
    DxcBuffer buf{src.data(), src.size(), DXC_CP_UTF8};
    ComPtr<IDxcResult> res;
    {
        // Leave the foreground compiler available for immediate draws. Each
        // preview worker owns its own DXC instance, with bounded parallelism.
        static std::counting_semaphore<3> slots(std::thread::hardware_concurrency() >= 8 ? 3 : 1);
        struct Permit {
            bool held;
            explicit Permit(bool acquire) : held(acquire) { if (held) slots.acquire(); }
            ~Permit() { if (held) slots.release(); }
        } permit(worker);
        thread_local ComPtr<IDxcCompiler3> local;
        if (worker && !local) g.create(CLSID_DxcCompiler, IID_PPV_ARGS(&local));
        std::unique_lock<std::mutex> lock(g.lock, std::defer_lock);
        IDxcCompiler3* compiler = worker ? local.Get() : nullptr;
        if (!compiler) {
            lock.lock();
            compiler = g.compiler.Get();
        }
        if (FAILED(compiler->Compile(&buf, args.data(), UINT32(args.size()), nullptr, IID_PPV_ARGS(&res)))) {
            err = "IDxcCompiler3::Compile failed";
            return nullptr;
        }
    }
    HRESULT status = E_FAIL;
    res->GetStatus(&status);
    ComPtr<IDxcBlobUtf8> errors;
    res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
    if (FAILED(status)) {
        err = errors && errors->GetStringLength() ? errors->GetStringPointer() : "?";
        return nullptr;
    }
    ComPtr<IDxcBlob> obj;
    if (FAILED(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr)) || !obj) {
        err = "no object";
        return nullptr;
    }
    if (!Signed(obj->GetBufferPointer(), obj->GetBufferSize())) {
        err = "DXIL not signed (dxil.dll not used)";
        return nullptr;
    }
    // a D3D blob like FXC's, which the renderer's caches hold
    ID3DBlob* out = nullptr;
    if (FAILED(D3DCreateBlob(obj->GetBufferSize(), &out))) {
        err = "D3DCreateBlob failed";
        return nullptr;
    }
    std::memcpy(out->GetBufferPointer(), obj->GetBufferPointer(), obj->GetBufferSize());
    return out;
}

bool IsDxil(const void* code, size_t size) {
    // DXBC container: "DXBC", digest[16], version u16 u16, size u32, part count u32, part offsets; a part is fourcc,
    // size, data
    const uint8_t* p = static_cast<const uint8_t*>(code);
    if (size < 32 || std::memcmp(p, "DXBC", 4) != 0) return false;
    uint32_t parts;
    std::memcpy(&parts, p + 28, 4);
    for (uint32_t i = 0; i < parts && 32 + 4 * (i + 1) <= size; i++) {
        uint32_t off;
        std::memcpy(&off, p + 32 + 4 * i, 4);
        if (off + 4 <= size && std::memcmp(p + off, "DXIL", 4) == 0) return true;
    }
    return false;
}

}  // namespace gpu::dxc
