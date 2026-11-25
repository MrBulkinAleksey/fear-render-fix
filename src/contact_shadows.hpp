#pragma once

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "contact_shadow_bytecode.hpp"

namespace contact_shadows {

// Sikkmod v3 point-light passes observed on the corridor lamp. They use at most s5 and
// have the same RGB/alpha epilogue. The glass pass after the scene copy is separate.
inline constexpr std::array<std::uint64_t, 3> LightShaders = {
    0x83fd5d6b2e9049f4, 0x7cd050b1022053f0, 0xd9624ece23129300
};
constexpr DWORD DepthSlot = 15;
constexpr UINT FirstConstant = 210;
using Constants = std::array<std::array<float, 4>, 6>;

inline std::vector<DWORD> Link(const std::vector<DWORD>& source)
{
    constexpr DWORD Version = 0xffff0300, End = 0xffff;
    if (source.empty() || source.front() != Version) return {};
    std::vector<DWORD> result{Version}, declarations, body;
    bool atEnd = false;
    for (std::size_t i = 1; i < source.size();) {
        const DWORD token = source[i];
        if (token == End) {
            atEnd = i + 1 == source.size();
            break;
        }
        const DWORD opcode = token & 0xffff;
        const bool comment = opcode == 0xfffe;
        const auto length = 1 + (comment ? (token >> 16) & 0x7fff : (token >> 24) & 0xf);
        if (length > source.size() - i) return {};
        if (!comment) {
            // def/defi, dcl, and executable instructions must precede the combined epilogue in that order.
            auto& section = opcode == 81 || opcode == 48 ? result : opcode == 31 ? declarations : body;
            section.insert(section.end(), source.begin() + i, source.begin() + i + length);
        }
        i += length;
    }

    // The matched shaders finish with mad_sat oC0.xyz (five words) and mov oC0.w (three words).
    constexpr DWORD Mad = 0x04000004, Mov = 0x02000001;
    constexpr DWORD SaturatedColor = 0x80170800, OutputAlpha = 0x80080800;
    if (!atEnd || body.size() < 8) return {};
    const auto epilogue = body.size() - 8;
    if (body[epilogue] != Mad || body[epilogue + 1] != SaturatedColor ||
        body[epilogue + 5] != Mov || body[epilogue + 6] != OutputAlpha) return {};

    result.insert(result.end(), std::begin(Literals), std::end(Literals));
    result.insert(result.end(), declarations.begin(), declarations.end());
    result.insert(result.end(), std::begin(Declarations), std::end(Declarations));
    body[epilogue + 1] = 0x8017001f; // r31.xyz instead of oC0.xyz, with the original saturate modifier
    result.insert(result.end(), body.begin(), body.end() - 3);
    result.insert(result.end(), std::begin(VisibilityCode), std::end(VisibilityCode));
    constexpr DWORD MultiplyVisibility[] = {0x03000005, 0x80070800, 0x80e4001f, 0x8000001e}; // mul oC0.xyz, r31, r30.x
    result.insert(result.end(), std::begin(MultiplyVisibility), std::end(MultiplyVisibility));
    result.insert(result.end(), body.end() - 3, body.end());
    result.push_back(End);
    return result;
}

class Shaders {
public:
    void Reset()
    {
        for (auto& entry : patches_) {
            if (entry.shader) IDirect3DPixelShader9_Release(entry.shader);
            entry = {};
        }
        device_ = nullptr;
    }

    IDirect3DPixelShader9* Get(IDirect3DDevice9* device, IDirect3DPixelShader9* source, std::size_t index, HRESULT& result)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        auto& entry = patches_[index];
        // A failed shader is tried again after a device reset.
        result = S_OK;
        if (entry.tried) return entry.shader;
        entry.tried = true;
        UINT size = 0;
        result = IDirect3DPixelShader9_GetFunction(source, nullptr, &size);
        if (FAILED(result)) return nullptr;
        if (!size || size > 65536 || size % sizeof(DWORD)) {
            result = D3DERR_INVALIDCALL;
            return nullptr;
        }
        std::vector<DWORD> original(size / sizeof(DWORD));
        result = IDirect3DPixelShader9_GetFunction(source, original.data(), &size);
        if (FAILED(result)) return nullptr;
        const auto patched = Link(original);
        result = patched.empty() ? D3DERR_INVALIDCALL : IDirect3DDevice9_CreatePixelShader(device, patched.data(), &entry.shader);
        return SUCCEEDED(result) ? entry.shader : nullptr;
    }

private:
    struct Patch { IDirect3DPixelShader9* shader = nullptr; bool tried = false; };
    std::array<Patch, LightShaders.size()> patches_{};
    IDirect3DDevice9* device_ = nullptr;
};

class Binding {
public:
    explicit Binding(const IDirect3DDevice9Vtbl& methods) : methods_(methods) {}
    ~Binding() { Restore(); }
    Binding(const Binding&) = delete;
    Binding& operator=(const Binding&) = delete;

    bool Apply(IDirect3DDevice9* device, IDirect3DPixelShader9* source, IDirect3DPixelShader9* patch,
        IDirect3DTexture9* depth, const Constants& constants)
    {
        for (std::size_t i = 0; i < SamplerStates.size(); ++i) {
            if (FAILED(IDirect3DDevice9_GetSamplerState(device, DepthSlot, SamplerStates[i], &sampler_[i]))) return false;
        }
        if (FAILED(IDirect3DDevice9_GetPixelShaderConstantF(device, FirstConstant, constants_[0].data(), constants_.size())) ||
            FAILED(IDirect3DDevice9_GetTexture(device, DepthSlot, &texture_))) return false;

        device_ = device;
        source_ = source;
        IDirect3DPixelShader9_AddRef(source);
        HRESULT result = methods_.SetTexture(device, DepthSlot, reinterpret_cast<IDirect3DBaseTexture9*>(depth));
        for (std::size_t i = 0; SUCCEEDED(result) && i < SamplerStates.size(); ++i)
            result = IDirect3DDevice9_SetSamplerState(device, DepthSlot, SamplerStates[i], Values[i]);
        if (SUCCEEDED(result))
            result = IDirect3DDevice9_SetPixelShaderConstantF(device, FirstConstant, constants[0].data(), constants.size());
        if (SUCCEEDED(result)) result = IDirect3DDevice9_SetPixelShader(device, patch);
        if (SUCCEEDED(result)) return true;
        Restore();
        return false;
    }

private:
    static constexpr std::array SamplerStates = {D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER,
        D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_SRGBTEXTURE};
    static constexpr DWORD Values[] = {D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, FALSE};
    const IDirect3DDevice9Vtbl& methods_;
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DPixelShader9* source_ = nullptr;
    IDirect3DBaseTexture9* texture_ = nullptr;
    std::array<DWORD, SamplerStates.size()> sampler_{};
    Constants constants_{};

    void Restore()
    {
        if (device_) {
            IDirect3DDevice9_SetPixelShader(device_, source_);
            IDirect3DDevice9_SetPixelShaderConstantF(device_, FirstConstant, constants_[0].data(), constants_.size());
            for (std::size_t i = 0; i < SamplerStates.size(); ++i)
                IDirect3DDevice9_SetSamplerState(device_, DepthSlot, SamplerStates[i], sampler_[i]);
            methods_.SetTexture(device_, DepthSlot, texture_);
            IDirect3DPixelShader9_Release(source_);
            device_ = nullptr;
        }
        if (texture_) IDirect3DBaseTexture9_Release(texture_);
        texture_ = nullptr;
    }
};

} // namespace contact_shadows
