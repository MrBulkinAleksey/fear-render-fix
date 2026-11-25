#pragma once

#include <d3d9.h>

namespace reflection_filter {

// The game samples a single-level scene copy. Supplying a half-size, filtered copy smooths
// only the SSR hit color; the ray march, material mask, and environment fallback are unchanged.
class SceneCopy {
public:
    void Reset()
    {
        if (source_) IDirect3DSurface9_Release(source_);
        if (surface_) IDirect3DSurface9_Release(surface_);
        if (texture_) IDirect3DTexture9_Release(texture_);
        *this = {};
    }

    void NewFrame() { copied_ = false; }
    void Invalidate(IDirect3DSurface9* destination)
    {
        if (destination == source_) copied_ = false;
    }

    IDirect3DTexture9* Filter(IDirect3DDevice9* device, const IDirect3DDevice9Vtbl& methods, IDirect3DBaseTexture9* scene)
    {
        if (IDirect3DBaseTexture9_GetType(scene) != D3DRTYPE_TEXTURE) return nullptr;
        auto* input = reinterpret_cast<IDirect3DTexture9*>(scene);
        if (device != device_) {
            Reset();
            device_ = device;
        }
        if (input == input_ && source_ && copied_) return texture_;

        D3DSURFACE_DESC desc{};
        if (FAILED(IDirect3DTexture9_GetLevelDesc(input, 0, &desc)) || !(desc.Usage & D3DUSAGE_RENDERTARGET) ||
            desc.Width < 128 || desc.Height < 128 ||
            (desc.Format != D3DFMT_A8R8G8B8 && desc.Format != D3DFMT_X8R8G8B8)) return nullptr;
        if (desc.Width != width_ || desc.Height != height_ || desc.Format != format_) {
            Reset();
            device_ = device;
            width_ = desc.Width;
            height_ = desc.Height;
            format_ = desc.Format;
            if (SUCCEEDED(IDirect3DDevice9_CreateTexture(device, (width_ + 1) / 2, (height_ + 1) / 2, 1,
                D3DUSAGE_RENDERTARGET, format_, D3DPOOL_DEFAULT, &texture_, nullptr))) {
                IDirect3DTexture9_GetSurfaceLevel(texture_, 0, &surface_);
            }
        }
        if (!surface_) return nullptr;
        if (input != input_) {
            if (source_) IDirect3DSurface9_Release(source_);
            source_ = nullptr;
            input_ = nullptr;
            if (FAILED(IDirect3DTexture9_GetSurfaceLevel(input, 0, &source_))) return nullptr;
            input_ = input;
        }

        copied_ = SUCCEEDED(methods.StretchRect(device, source_, nullptr, surface_, nullptr, D3DTEXF_LINEAR));
        return copied_ ? texture_ : nullptr;
    }

private:
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DTexture9* input_ = nullptr; // source_ holds the container alive until the next input
    IDirect3DSurface9* source_ = nullptr;
    IDirect3DTexture9* texture_ = nullptr;
    IDirect3DSurface9* surface_ = nullptr;
    UINT width_ = 0, height_ = 0;
    D3DFORMAT format_ = D3DFMT_UNKNOWN;
    bool copied_ = false;
};

} // namespace reflection_filter
