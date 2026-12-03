#pragma once

#define WIDL_C_INLINE_WRAPPERS
#include <d3d12.h>
#undef WIDL_C_INLINE_WRAPPERS

#include <algorithm>
#include <array>

namespace d3d9on12 {

// IDirect3DDevice9On12 ABI for the cross-build, which does not ship d3d9on12.h.
struct Device;
struct DeviceMethods {
    HRESULT (WINAPI* QueryInterface)(Device*, REFIID, void**);
    ULONG (WINAPI* AddRef)(Device*);
    ULONG (WINAPI* Release)(Device*);
    HRESULT (WINAPI* GetD3D12Device)(Device*, REFIID, void**);
    HRESULT (WINAPI* UnwrapUnderlyingResource)(Device*, IDirect3DResource9*, ID3D12CommandQueue*, REFIID, void**);
    HRESULT (WINAPI* ReturnUnderlyingResource)(Device*, IDirect3DResource9*, UINT, UINT64*, ID3D12Fence**);
};
struct Device {
    const DeviceMethods* methods;
};

constexpr GUID DeviceId{0xe7fda234, 0xb589, 0x4049, {0x94, 0x0d, 0x88, 0x78, 0x97, 0x75, 0x31, 0xc8}};
constexpr GUID Device12Id{0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
constexpr GUID Queue12Id{0x0ec870a6, 0x5d7e, 0x4c22, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed}};
constexpr GUID Resource12Id{0x696442be, 0xa72e, 0x4059, {0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad}};

using Log = void (*)(const char*, ...);

inline bool ProbeTexture(Device* interop, ID3D12CommandQueue* queue, IDirect3DResource9* texture,
    const char* name, Log log)
{
    ID3D12Resource* resource = nullptr;
    const HRESULT unwrap = interop->methods->UnwrapUnderlyingResource(interop, texture, queue, Resource12Id,
        reinterpret_cast<void**>(&resource));
    if (FAILED(unwrap) || !resource) {
        log("error stage=d3d9on12-texture name=%s unwrap=0x%08X", name, unsigned(unwrap));
        return false;
    }
    const auto desc = ID3D12Resource_GetDesc(resource);
    // The probe only reads the resource description. No GPU work needs a return fence.
    const HRESULT returned = interop->methods->ReturnUnderlyingResource(interop, texture, 0, nullptr, nullptr);
    ID3D12Resource_Release(resource);
    log("%s stage=d3d9on12-texture name=%s size=%llux%u dxgi_format=%u samples=%u return=0x%08X",
        SUCCEEDED(returned) ? "status" : "error", name, static_cast<unsigned long long>(desc.Width), desc.Height,
        unsigned(desc.Format), desc.SampleDesc.Count, unsigned(returned));
    return SUCCEEDED(returned);
}

struct Probe {
    bool enabled = false;
    IDirect3DDevice9* device = nullptr;
    bool identified = false;
    bool on12 = false;
    bool inspected = false;
    LARGE_INTEGER frequency{};
    LARGE_INTEGER lastPresent{};
    std::array<double, 240> intervals{};
    std::size_t count = 0;

    void Reset()
    {
        identified = false;
        inspected = false;
        lastPresent = {};
        count = 0;
    }

    void Identify(IDirect3DDevice9* current, Log log)
    {
        if (identified && device == current) return;
        device = current;
        inspected = false;
        lastPresent = {};
        count = 0;
        Device* interop = nullptr;
        const HRESULT result = IDirect3DDevice9_QueryInterface(current, DeviceId, reinterpret_cast<void**>(&interop));
        on12 = SUCCEEDED(result) && interop;
        if (interop) interop->methods->Release(interop);
        identified = true;
        if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
        log("status stage=render-backend d3d9on12=%d query=0x%08X", on12, unsigned(result));
    }

    bool WantsTextures(IDirect3DDevice9* current, Log log)
    {
        if (!enabled) return false;
        Identify(current, log);
        return on12 && !inspected;
    }

    void Inspect(IDirect3DDevice9* current, IDirect3DTexture9* color, IDirect3DTexture9* depth, Log log)
    {
        inspected = true;
        if (!color || !depth) {
            log("error stage=d3d9on12-probe-inputs color=%d packed_depth=%d", color != nullptr, depth != nullptr);
            return;
        }
        Device* interop = nullptr;
        HRESULT result = IDirect3DDevice9_QueryInterface(current, DeviceId, reinterpret_cast<void**>(&interop));
        if (FAILED(result) || !interop) {
            log("error stage=d3d9on12-query hresult=0x%08X", unsigned(result));
            return;
        }
        ID3D12Device* d3d12 = nullptr;
        result = interop->methods->GetD3D12Device(interop, Device12Id, reinterpret_cast<void**>(&d3d12));
        ID3D12CommandQueue* queue = nullptr;
        if (SUCCEEDED(result) && d3d12) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
            const HRESULT features = ID3D12Device_CheckFeatureSupport(d3d12, D3D12_FEATURE_D3D12_OPTIONS5,
                &options, sizeof(options));
            log("status stage=d3d9on12-dxr tier=%u hresult=0x%08X", unsigned(options.RaytracingTier), unsigned(features));
            D3D12_COMMAND_QUEUE_DESC desc{};
            desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            result = ID3D12Device_CreateCommandQueue(d3d12, &desc, Queue12Id, reinterpret_cast<void**>(&queue));
        }
        if (SUCCEEDED(result) && queue) {
            const bool colorReady = ProbeTexture(interop, queue, reinterpret_cast<IDirect3DResource9*>(color), "scene-color", log);
            const bool depthReady = ProbeTexture(interop, queue, reinterpret_cast<IDirect3DResource9*>(depth), "packed-depth", log);
            log("status stage=d3d9on12-interop color=%d packed_depth=%d", colorReady, depthReady);
            ID3D12CommandQueue_Release(queue);
        } else {
            log("error stage=d3d9on12-queue device=%d hresult=0x%08X", d3d12 != nullptr, unsigned(result));
        }
        if (d3d12) ID3D12Device_Release(d3d12);
        interop->methods->Release(interop);
    }

    void Present(IDirect3DDevice9* current, HRESULT status, Log log)
    {
        if (!enabled) return;
        if (status != D3D_OK) {
            lastPresent = {};
            count = 0;
            return;
        }
        Identify(current, log);
        if (!frequency.QuadPart) return;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (lastPresent.QuadPart) {
            const double ms = 1000.0 * double(now.QuadPart - lastPresent.QuadPart) / double(frequency.QuadPart);
            intervals[count++] = ms;
        }
        lastPresent = now;
        if (count != intervals.size()) return;
        std::sort(intervals.begin(), intervals.end());
        const double median = (intervals[count / 2 - 1] + intervals[count / 2]) * 0.5;
        log("status stage=render-pacing d3d9on12=%d samples=%u median_ms=%.3f p95_ms=%.3f max_ms=%.3f",
            on12, unsigned(count), median, intervals[count * 95 / 100 - 1], intervals.back());
        count = 0;
    }
};

} // namespace d3d9on12
