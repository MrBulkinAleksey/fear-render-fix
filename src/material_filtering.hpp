#pragma once

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

namespace material_filtering {

struct Sampler {
    DWORD minFilter = 0;
    DWORD mipFilter = 0;
    DWORD maxAnisotropy = 0;

    bool Read(IDirect3DDevice9* device, DWORD slot)
    {
        return SUCCEEDED(IDirect3DDevice9_GetSamplerState(device, slot, D3DSAMP_MINFILTER, &minFilter)) &&
            SUCCEEDED(IDirect3DDevice9_GetSamplerState(device, slot, D3DSAMP_MIPFILTER, &mipFilter)) &&
            SUCCEEDED(IDirect3DDevice9_GetSamplerState(device, slot, D3DSAMP_MAXANISOTROPY, &maxAnisotropy));
    }
};

inline DWORD AnisotropyLimit(IDirect3DDevice9* device)
{
    D3DCAPS9 caps{};
    if (FAILED(IDirect3DDevice9_GetDeviceCaps(device, &caps)) ||
        !(caps.TextureFilterCaps & D3DPTFILTERCAPS_MINFANISOTROPIC)) return 1;
    return caps.MaxAnisotropy;
}

// Apply only to the active material shader's samplers for the actual draw. D3DX effects and
// the game's sampler cache can reuse the same slots for packed depth or screen-space textures.
class Draw {
public:
    // anisotropy on the normal and specular maps; lodBias (negative, 0 for none) on every material texture
    Draw(IDirect3DDevice9* device, std::uint16_t slots, DWORD anisotropy, std::uint16_t textures = 0, float lodBias = 0.0f)
        : device_(device)
    {
        if (lodBias < 0.0f) {
            for (; textures; textures &= textures - 1) {
                const DWORD slot = std::countr_zero(textures);
                DWORD mip = D3DTEXF_NONE, bias = 0;
                if (FAILED(IDirect3DDevice9_GetSamplerState(device, slot, D3DSAMP_MIPFILTER, &mip)) || mip == D3DTEXF_NONE ||
                    FAILED(IDirect3DDevice9_GetSamplerState(device, slot, D3DSAMP_MIPMAPLODBIAS, &bias))) continue;
                // On top of a bias the game set itself
                const float value = std::bit_cast<float>(bias) + lodBias;
                if (FAILED(IDirect3DDevice9_SetSamplerState(device, slot, D3DSAMP_MIPMAPLODBIAS, std::bit_cast<DWORD>(value)))) continue;
                biased_[biasCount_++] = {slot, bias};
            }
        }
        if (anisotropy <= 1) return;
        for (; slots; slots &= slots - 1) {
            const DWORD slot = std::countr_zero(slots);
            Sampler sampler;
            if (!sampler.Read(device, slot) || sampler.mipFilter == D3DTEXF_NONE ||
                (sampler.minFilter != D3DTEXF_LINEAR && sampler.minFilter != D3DTEXF_ANISOTROPIC)) continue;

            const DWORD target = sampler.minFilter == D3DTEXF_ANISOTROPIC
                ? std::max(sampler.maxAnisotropy, anisotropy) : anisotropy;
            const bool changeMax = target != sampler.maxAnisotropy;
            const bool changeMin = sampler.minFilter != D3DTEXF_ANISOTROPIC;
            if (!changeMax && !changeMin) continue;
            if (changeMax && FAILED(IDirect3DDevice9_SetSamplerState(device, slot, D3DSAMP_MAXANISOTROPY, target))) continue;
            if (changeMin && FAILED(IDirect3DDevice9_SetSamplerState(device, slot, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC))) {
                if (changeMax) IDirect3DDevice9_SetSamplerState(device, slot, D3DSAMP_MAXANISOTROPY, sampler.maxAnisotropy);
                continue;
            }
            restore_[count_++] = {slot, sampler, changeMax, changeMin};
        }
    }

    ~Draw()
    {
        for (unsigned i = 0; i < biasCount_; ++i)
            IDirect3DDevice9_SetSamplerState(device_, biased_[i].slot, D3DSAMP_MIPMAPLODBIAS, biased_[i].bias);
        for (unsigned i = 0; i < count_; ++i) {
            const auto& restore = restore_[i];
            if (restore.minFilter)
                IDirect3DDevice9_SetSamplerState(device_, restore.slot, D3DSAMP_MINFILTER, restore.sampler.minFilter);
            if (restore.maxAnisotropy)
                IDirect3DDevice9_SetSamplerState(device_, restore.slot, D3DSAMP_MAXANISOTROPY, restore.sampler.maxAnisotropy);
        }
    }

    Draw(const Draw&) = delete;
    Draw& operator=(const Draw&) = delete;

private:
    struct Restore {
        DWORD slot;
        Sampler sampler;
        bool maxAnisotropy;
        bool minFilter;
    };
    struct Bias {
        DWORD slot;
        DWORD bias;
    };
    IDirect3DDevice9* device_;
    std::array<Restore, 16> restore_;
    unsigned count_ = 0;
    std::array<Bias, 16> biased_;
    unsigned biasCount_ = 0;
};

} // namespace material_filtering
