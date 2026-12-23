#pragma once
// GPU time of one pass a frame, by timestamp queries. Each of kSlots frames in flight has its own pair; a slot is
// read back when it comes round again, by which time the renderer has waited for that frame.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstring>

namespace gpu {

class GpuTimer {
public:
    static constexpr uint32_t kSlots = 3;

    bool Init(ID3D12Device* dev, ID3D12CommandQueue* queue) {
        if (!queue || FAILED(queue->GetTimestampFrequency(&freq_)) || !freq_) return false;
        D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * 2, 0};
        if (FAILED(dev->CreateQueryHeap(&q, IID_PPV_ARGS(&heap_)))) return false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = kSlots * 2 * sizeof(uint64_t);
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, IID_PPV_ARGS(&readback_)));
    }
    // reads what the slot measured kSlots frames ago, then starts it again
    void Begin(ID3D12GraphicsCommandList* cl, uint32_t frame) {
        if (!heap_) return;
        uint32_t s = frame % kSlots;
        if (used_[s]) {
            uint64_t t[2] = {};
            D3D12_RANGE r{s * 16, s * 16 + 16};
            void* p = nullptr;
            if (SUCCEEDED(readback_->Map(0, &r, &p))) {
                std::memcpy(t, static_cast<uint8_t*>(p) + s * 16, 16);
                D3D12_RANGE none{0, 0};
                readback_->Unmap(0, &none);
                if (t[1] > t[0]) {
                    float ms = float(double(t[1] - t[0]) * 1000.0 / double(freq_));
                    avg_ = n_ ? avg_ * 0.95f + ms * 0.05f : ms;
                    last_ = ms;
                    n_++;
                }
                // from one start to the next (a timer begun once a frame: the GPU's frame, all it ran between)
                if (last0_ && t[0] > last0_) {
                    float p = float(double(t[0] - last0_) * 1000.0 / double(freq_));
                    if (p < 250.0f) period_ = m_ ? period_ * 0.95f + p * 0.05f : p, m_++;
                }
                last0_ = t[0];
            }
        }
        cl->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, s * 2);
        open_ = s;
    }
    void End(ID3D12GraphicsCommandList* cl) {
        if (!heap_ || open_ >= kSlots) return;
        cl->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, open_ * 2 + 1);
        cl->ResolveQueryData(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, open_ * 2, 2, readback_.Get(), open_ * 16);
        used_[open_] = true;
        open_ = kSlots;
    }
    float Ms() const { return avg_; }  // smoothed
    bool Measured() const { return n_ > 0; }
    float LastMs() const { return last_; }  // the latest measurement, unsmoothed
    uint32_t Count() const { return n_; }   // measurements so far (a new one when it changes)
    float PeriodMs() const { return period_; }  // smoothed, from one Begin to the next
    bool PeriodMeasured() const { return m_ > 0; }

private:
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback_;
    uint64_t freq_ = 0;
    bool used_[kSlots] = {};
    uint32_t open_ = kSlots;
    float avg_ = 0, last_ = 0;
    uint32_t n_ = 0;
    uint64_t last0_ = 0;
    float period_ = 0;
    uint32_t m_ = 0;
};

}  // namespace gpu
