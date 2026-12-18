#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <mutex>
#include "core/log.h"
#include "kernel/kernel.h"

namespace gpu::fault {
using Microsoft::WRL::ComPtr;
inline bool markers = false;

inline void Configure() {
    if (!GetEnvironmentVariableW(L"XBE_DRED", nullptr, 0)) return;
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
    if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&settings)))) {
        LOGE("DRED: settings unavailable");
        return;
    }
    settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
#ifdef __ID3D12DeviceRemovedExtendedDataSettings1_INTERFACE_DEFINED__
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> contexts;
    if (SUCCEEDED(settings.As(&contexts))) {
        contexts->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        markers = true;
    }
#endif
    LOGR("DRED: breadcrumbs and page faults enabled, marker contexts %d", int(markers));
}

template<class Node> inline void DumpNodes(const Node* node) {
    for (unsigned i = 0; node && i < 64; ++i, node = node->pNext) {
        if (!node->pLastBreadcrumbValue) continue;
        const UINT done = *node->pLastBreadcrumbValue;
        if (done >= node->BreadcrumbCount) continue;
        LOGE("DRED: list %p completed %u of %u operations", (void*)node->pCommandList, done, node->BreadcrumbCount);
        if (node->pCommandHistory && node->BreadcrumbCount - done <= 65536)
            LOGE("DRED: next operation enum %u", unsigned(node->pCommandHistory[done % 65536]));
        if constexpr (requires { node->pBreadcrumbContexts; }) {
            const wchar_t* label = nullptr;
            UINT nearest = 0;
            for (UINT j = 0; node->pBreadcrumbContexts && j < node->BreadcrumbContextsCount; ++j) {
                const auto& c = node->pBreadcrumbContexts[j];
                if (c.BreadcrumbIndex <= done && c.BreadcrumbIndex >= nearest) {
                    nearest = c.BreadcrumbIndex;
                    label = c.pContextString;
                }
            }
            if (label) LOGE("DRED: preceding marker %u: %.160ls", nearest, label);
        }
    }
}

inline void Dump(ID3D12Device* dev) {
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dred)))) {
        LOGE("DRED: unavailable");
        return;
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT page{};
    HRESULT hr = dred->GetPageFaultAllocationOutput(&page);
    LOGE("DRED: page fault query %08lX, address %016llX", hr, (unsigned long long)page.PageFaultVA);
    if (SUCCEEDED(hr)) {
        for (int freed = 0; freed < 2; ++freed) {
            auto* n = freed ? page.pHeadRecentFreedAllocationNode : page.pHeadExistingAllocationNode;
            for (int i = 0; n && i < 12; ++i, n = n->pNext)
                LOGE("DRED: %s allocation type %u, %s", freed ? "recently freed" : "live",
                     unsigned(n->AllocationType), n->ObjectNameA ? n->ObjectNameA : "(unnamed)");
        }
    }
#ifdef __ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__
    ComPtr<ID3D12DeviceRemovedExtendedData1> extended;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 out1{};
    if (SUCCEEDED(dred.As(&extended)) && SUCCEEDED(extended->GetAutoBreadcrumbsOutput1(&out1))) {
        DumpNodes(out1.pHeadAutoBreadcrumbNode);
        return;
    }
#endif
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT out{};
    hr = dred->GetAutoBreadcrumbsOutput(&out);
    if (SUCCEEDED(hr)) DumpNodes(out.pHeadAutoBreadcrumbNode);
    else LOGE("DRED: breadcrumb query %08lX. Reproduce with XBE_DRED=1", hr);
}

// Serialize the render, game and pipeline threads through the first fault report.
[[noreturn]] inline void Stop(ID3D12Device* dev, HRESULT hr, const char* where) {
    static std::mutex lock;
    std::lock_guard guard(lock);
    const HRESULT reason = dev->GetDeviceRemovedReason();
    LOGE("d3d12: stopping at %s (hr %08lX, device %08lX)", where, hr, reason);
    logx::Flush();
    if (FAILED(reason)) Dump(dev);
    kernel::Shutdown(1);
}
inline void Check(ID3D12Device* dev, HRESULT hr, const char* where) {
    if (FAILED(hr)) Stop(dev, hr, where);
}
} // namespace gpu::fault
