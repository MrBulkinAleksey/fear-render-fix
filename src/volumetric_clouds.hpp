#pragma once

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "fsr_camera.hpp"
#include "shader_bytecode.hpp"
#include "volumetric_cloud_noise.hpp"

namespace volumetric_clouds {

#include "volumetric_clouds_bytecode.hpp"

constexpr DWORD CoverageSlot = 14, DetailSlot = 15;
constexpr UINT FirstConstant = 210;
using Constants = std::array<std::array<float, 4>, 4>;

inline bool ProjectRays(const float (&clip)[4][4], const D3DVIEWPORT9& viewport, Constants& constants)
{
    if (!viewport.Width || !viewport.Height) return false;
    // The sky shader transforms its own geometry. Invert only the direction part of clip x, y, w,
    // which remains valid for a sky camera whose origin or clip z differs from the scene camera.
    fsr_live::Matrix screen{};
    constexpr unsigned ClipRows[] = {0, 1, 3};
    for (unsigned row = 0; row < 3; ++row)
        for (unsigned col = 0; col < 3; ++col) {
            const float value = clip[ClipRows[row]][col];
            if (!std::isfinite(value)) return false;
            screen[row][col] = value;
        }
    screen[3][3] = 1.0;
    try {
        const auto rays = fsr_live::Inverse(screen);
        const double sx = 2.0 / viewport.Width, sy = -2.0 / viewport.Height;
        const double ox = -1.0 - sx * viewport.X, oy = 1.0 - sy * viewport.Y;
        for (unsigned i = 0; i < 3; ++i) {
            const auto& row = rays[i];
            constants[i] = {float(row[0] * sx), float(row[1] * sy), float(row[0] * ox + row[1] * oy + row[2]), 0.0f};
        }
        return true;
    } catch (const std::runtime_error&) {
        return false;
    }
}

constexpr DWORD RegisterType(DWORD token)
{
    return ((token >> 28) & 7) | ((token >> 8) & 0x18);
}

inline std::vector<DWORD> Link(std::span<const DWORD> sky)
{
    constexpr DWORD Version = 0xffff0300, End = 0xffff;
    constexpr DWORD SavedSky = 0x8000001f; // r31, with the original source swizzle or destination mask
    constexpr unsigned LiteralBase = 160;
    if (sky.empty() || sky.front() != Version || sky.back() != End) return {};

    std::vector<DWORD> definitions{Version}, declarations, skyBody, cloudsBody;
    // Both known sky shaders use s0, low constants/temporaries, and a straight-line write to oC0.
    // The compiled cloud shader reads that color via its single COLOR0 input.
    const auto append = [&](std::span<const DWORD> code, bool clouds) {
        DWORD written = 0;
        for (std::size_t i = 1; i + 1 < code.size();) {
            const DWORD opcode = code[i] & 0xffff;
            const auto length = shader_bytecode::TokenLength(code, i);
            if (!length) return false;
            auto instruction = code.subspan(i, length);
            i += length;
            if (opcode == D3DSIO_COMMENT) continue;
            const bool definition = opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI;
            const bool declaration = opcode == D3DSIO_DCL;
            if (clouds && declaration && RegisterType(instruction[2]) == D3DSPR_INPUT) continue;
            auto& target = definition ? definitions : declaration ? declarations : clouds ? cloudsBody : skyBody;
            const auto start = target.size();
            target.insert(target.end(), instruction.begin(), instruction.end());
            for (std::size_t p = declaration ? 2 : 1; p < (definition ? 2 : length); ++p) {
                const DWORD token = instruction[p], type = RegisterType(token), reg = token & 0x7ff;
                if (!(token & 0x80000000) || (token & 0x2000) || (type == D3DSPR_TEMP && reg >= 31)) return false;
                auto& result = target[start + p];
                if (!clouds && type == D3DSPR_COLOROUT && p == 1 && reg == 0) {
                    written |= token & 0xf0000;
                    result = SavedSky | (token & 0x0fff0000);
                }
                if (!clouds && ((type == D3DSPR_CONST && reg >= LiteralBase) || type == D3DSPR_CONSTINT ||
                    type == D3DSPR_MISCTYPE || (type == D3DSPR_SAMPLER && reg >= CoverageSlot))) return false;
                if (clouds && type == D3DSPR_INPUT) {
                    if (reg != 0) return false;
                    result = SavedSky | (token & 0x0fff0000);
                }
                if (clouds && type == D3DSPR_CONST && reg < FirstConstant) {
                    if (reg >= FirstConstant - LiteralBase) return false;
                    result += LiteralBase;
                }
            }
        }
        return clouds || written == 0xf0000;
    };
    if (!append(sky, false) || !append(CloudBytecode, true)) return {};
    for (const auto* section : {&declarations, &skyBody, &cloudsBody})
        definitions.insert(definitions.end(), section->begin(), section->end());
    definitions.push_back(End);
    return definitions;
}

class Resources {
public:
    void Reset()
    {
        for (auto& entry : shaders_) {
            if (entry.shader) IDirect3DPixelShader9_Release(entry.shader);
            entry = {};
        }
        if (overlay_.shader) IDirect3DPixelShader9_Release(overlay_.shader);
        overlay_ = {};
        if (coverage_) IDirect3DTexture9_Release(coverage_);
        if (detail_) IDirect3DVolumeTexture9_Release(detail_);
        device_ = nullptr;
        coverage_ = nullptr;
        detail_ = nullptr;
        texturesAttempted_ = false;
    }

    IDirect3DPixelShader9* Get(IDirect3DDevice9* device, IDirect3DPixelShader9* source, bool cube, HRESULT& result)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        result = S_OK;
        if (!texturesAttempted_) {
            texturesAttempted_ = true;
            result = CreateCoverage(device, &coverage_);
            if (SUCCEEDED(result)) result = CreateDetail(device, &detail_);
            if (FAILED(result) && coverage_) {
                IDirect3DTexture9_Release(coverage_);
                coverage_ = nullptr;
            }
        }
        if (!coverage_ || !detail_) return nullptr;
        auto& entry = shaders_[cube ? 1 : 0];
        if (entry.attempted) return entry.shader;
        entry.attempted = true;
        UINT size = 0;
        result = IDirect3DPixelShader9_GetFunction(source, nullptr, &size);
        if (FAILED(result)) return nullptr;
        if (!size || size > 65536 || size % sizeof(DWORD)) {
            result = D3DERR_INVALIDCALL;
            return nullptr;
        }
        std::vector<DWORD> code(size / sizeof(DWORD));
        result = IDirect3DPixelShader9_GetFunction(source, code.data(), &size);
        if (FAILED(result)) return nullptr;
        const auto linked = Link(code);
        result = linked.empty() ? D3DERR_INVALIDCALL : IDirect3DDevice9_CreatePixelShader(device, linked.data(), &entry.shader);
        return SUCCEEDED(result) ? entry.shader : nullptr;
    }

    IDirect3DPixelShader9* GetOverlay(IDirect3DDevice9* device, HRESULT& result)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        result = S_OK;
        if (!texturesAttempted_) {
            texturesAttempted_ = true;
            result = CreateCoverage(device, &coverage_);
            if (SUCCEEDED(result)) result = CreateDetail(device, &detail_);
            if (FAILED(result) && coverage_) {
                IDirect3DTexture9_Release(coverage_);
                coverage_ = nullptr;
            }
        }
        if (!coverage_ || !detail_) return nullptr;
        if (overlay_.attempted) return overlay_.shader;
        overlay_.attempted = true;
        result = IDirect3DDevice9_CreatePixelShader(device, CloudOverlayBytecode, &overlay_.shader);
        return SUCCEEDED(result) ? overlay_.shader : nullptr;
    }

    IDirect3DBaseTexture9* CoverageTexture() const { return reinterpret_cast<IDirect3DBaseTexture9*>(coverage_); }
    IDirect3DBaseTexture9* DetailTexture() const { return reinterpret_cast<IDirect3DBaseTexture9*>(detail_); }

private:
    struct Entry {
        bool attempted = false;
        IDirect3DPixelShader9* shader = nullptr;
    };
    std::array<Entry, 2> shaders_{};
    Entry overlay_{};
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DTexture9* coverage_ = nullptr;
    IDirect3DVolumeTexture9* detail_ = nullptr;
    bool texturesAttempted_ = false;
};

class Binding {
public:
    Binding() = default;
    Binding(const Binding&) = delete;
    Binding& operator=(const Binding&) = delete;
    ~Binding() { Restore(); }

    bool Apply(IDirect3DDevice9* device, const IDirect3DDevice9Vtbl& methods, IDirect3DPixelShader9* source,
        IDirect3DPixelShader9* patched, const Resources& resources, const Constants& constants)
    {
        if (FAILED(IDirect3DDevice9_GetPixelShaderConstantF(device, FirstConstant, constants_[0].data(), constants_.size()))) return false;
        for (std::size_t i = 0; i < Slots.size(); ++i)
            for (std::size_t j = 0; j < States.size(); ++j)
                if (FAILED(IDirect3DDevice9_GetSamplerState(device, Slots[i], States[j], &samplers_[i][j]))) return false;

        const std::array textures{resources.CoverageTexture(), resources.DetailTexture()};
        HRESULT result = S_OK;
        device_ = device;
        methods_ = &methods;
        shader_ = source;
        IDirect3DPixelShader9_AddRef(source);
        for (std::size_t i = 0; i < Slots.size() && SUCCEEDED(result); ++i) {
            const DWORD slot = Slots[i];
            result = IDirect3DDevice9_GetTexture(device, slot, &textures_[i]);
            if (FAILED(result)) break;
            ++savedSlots_;
            result = methods.SetTexture(device, slot, textures[i]);
            for (std::size_t j = 0; j < States.size() && SUCCEEDED(result); ++j)
                result = IDirect3DDevice9_SetSamplerState(device, slot, States[j], Values[i][j]);
        }
        if (SUCCEEDED(result))
            result = IDirect3DDevice9_SetPixelShaderConstantF(device, FirstConstant, constants[0].data(), constants.size());
        if (SUCCEEDED(result)) result = IDirect3DDevice9_SetPixelShader(device, patched);
        if (SUCCEEDED(result)) return true;
        Restore();
        return false;
    }

private:
    static constexpr std::array Slots = {CoverageSlot, DetailSlot};
    static constexpr std::array States = {D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW,
        D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE, D3DSAMP_MAXMIPLEVEL};
    static constexpr DWORD Values[Slots.size()][States.size()] = {
        {D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_POINT, FALSE, 0},
        {D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, FALSE, 0},
    };
    IDirect3DDevice9* device_ = nullptr;
    const IDirect3DDevice9Vtbl* methods_ = nullptr;
    IDirect3DPixelShader9* shader_ = nullptr;
    std::size_t savedSlots_ = 0;
    std::array<IDirect3DBaseTexture9*, Slots.size()> textures_{};
    std::array<std::array<DWORD, States.size()>, Slots.size()> samplers_{};
    Constants constants_{};

    void Restore()
    {
        if (!device_) return;
        IDirect3DDevice9_SetPixelShader(device_, shader_);
        IDirect3DDevice9_SetPixelShaderConstantF(device_, FirstConstant, constants_[0].data(), constants_.size());
        for (std::size_t i = 0; i < savedSlots_; ++i) {
            methods_->SetTexture(device_, Slots[i], textures_[i]);
            for (std::size_t j = 0; j < States.size(); ++j)
                IDirect3DDevice9_SetSamplerState(device_, Slots[i], States[j], samplers_[i][j]);
            if (textures_[i]) IDirect3DBaseTexture9_Release(textures_[i]);
        }
        IDirect3DPixelShader9_Release(shader_);
        savedSlots_ = 0;
        device_ = nullptr;
    }
};

} // namespace volumetric_clouds
