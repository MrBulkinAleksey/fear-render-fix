#pragma once

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

#include "contact_shadow_bytecode.hpp"
#include "lamp_shadow_bytecode.hpp"

namespace contact_shadows {

constexpr DWORD DepthSlot = 15;
constexpr DWORD LampSlot = 14;
constexpr UINT FirstConstant = 210;
using Constants = std::array<std::array<float, 4>, 6>;

constexpr DWORD RegisterType(DWORD token)
{
    return ((token >> 28) & 7) | ((token >> 8) & 0x18);
}

static_assert(std::size(Declarations) == 6 && RegisterType(Declarations[2]) == D3DSPR_MISCTYPE &&
    RegisterType(Declarations[5]) == D3DSPR_SAMPLER);

inline std::vector<DWORD> Link(const std::vector<DWORD>& source, bool lamp = false)
{
    constexpr DWORD Version = 0xffff0300, End = 0xffff;
    if (source.empty() || source.front() != Version) return {};
    std::vector<DWORD> result{Version}, declarations, body;
    bool atEnd = false;
    bool hasPosition = false;
    DWORD colorMask = 0;
    unsigned branchDepth = 0;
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
        if (comment) {
            i += length;
            continue;
        }
        if (opcode == D3DSIO_CALL || opcode == D3DSIO_CALLNZ || opcode == D3DSIO_LABEL || opcode == D3DSIO_RET) return {};
        const bool literal = opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI || opcode == D3DSIO_DEFB;
        const bool declaration = opcode == D3DSIO_DCL;
        DWORD writeMask = 0;
        for (std::size_t p = declaration ? 2 : 1; p < (literal ? std::min<std::size_t>(length, 2) : length); ++p) {
            const DWORD operand = source[i + p];
            const DWORD type = RegisterType(operand), reg = operand & 0x7ff;
            // The appended pass reserves r30/r31, s15, i15 and c200-c223, and uses s14 for a lamp atlas.
            if (!(operand & 0x80000000) || (operand & 0x2000) ||
                (type == D3DSPR_TEMP && reg >= 30) || (type == D3DSPR_SAMPLER && (reg == DepthSlot || (lamp && reg == LampSlot))) ||
                (type == D3DSPR_CONSTINT && reg == 15) || (type == D3DSPR_CONST && reg >= 200) ||
                type == D3DSPR_DEPTHOUT) return {};
            if (type == D3DSPR_MISCTYPE && reg == 0 && declaration) {
                if ((operand & 0x30000) != 0x30000) return {};
                hasPosition = true;
            }
            if (type == D3DSPR_COLOROUT) {
                if (p != 1 || reg != 0 || declaration || literal || (token & 0x10000000)) return {};
                writeMask = operand & 0xf0000;
                if (!writeMask || (colorMask & writeMask)) return {};
            }
        }
        if (opcode == D3DSIO_IF || opcode == D3DSIO_IFC) ++branchDepth;
        else if (opcode == D3DSIO_ENDIF) {
            if (!branchDepth) return {};
            --branchDepth;
        }
        // Unconditional writes to oC0 are redirected to r31 even if fxc /O3 interleaves
        // other instructions (e.g. texkill or .w setup) between oC0.xyz and oC0.w.
        if (writeMask && branchDepth) return {};
        auto& section = literal ? result : declaration ? declarations : body;
        const auto start = section.size();
        section.insert(section.end(), source.begin() + i, source.begin() + i + length);
        if (writeMask) {
            section[start + 1] = (section[start + 1] & ~0xfff) | 31; // oC0 -> r31, keep mask and modifiers
            colorMask |= writeMask;
        }
        i += length;
    }
    if (!atEnd || colorMask != 0xf0000) return {};

    const std::span<const std::uint32_t> literals = lamp ? std::span<const std::uint32_t>(lamp_shadow_code::Literals) : Literals;
    const std::span<const std::uint32_t> declarationsToAdd =
        lamp ? std::span<const std::uint32_t>(lamp_shadow_code::Declarations) : Declarations;
    const std::span<const std::uint32_t> code = lamp ? std::span<const std::uint32_t>(lamp_shadow_code::VisibilityCode) : VisibilityCode;
    result.insert(result.end(), literals.begin(), literals.end());
    constexpr DWORD Cutoff[] = {0x05000051, 0xa00f00d0, 0x3b808081, 0, 0, 0}; // def c208, 1/255, 0, 0, 0
    result.insert(result.end(), std::begin(Cutoff), std::end(Cutoff));
    result.insert(result.end(), declarations.begin(), declarations.end());
    for (std::size_t i = 0; i < declarationsToAdd.size(); i += 3)
        if (!hasPosition || RegisterType(declarationsToAdd[i + 2]) != D3DSPR_MISCTYPE)
            result.insert(result.end(), declarationsToAdd.begin() + i, declarationsToAdd.begin() + i + 3);
    result.insert(result.end(), body.begin(), body.end());
    constexpr DWORD SkipDarkLight[] = {
        0x0300000b, 0x8001001e, 0x8000001f, 0x8055001f, // max r30.x, r31.x, r31.y
        0x0300000b, 0x8001001e, 0x8000001e, 0x80aa001f, // max r30.x, r30.x, r31.z
        0x02010029, 0x8000001e, 0xa00000d0,             // if_gt r30.x, c208.x
    };
    result.insert(result.end(), std::begin(SkipDarkLight), std::end(SkipDarkLight));
    result.insert(result.end(), code.begin(), code.end());
    constexpr DWORD Output[] = {
        0x03000005, 0x8007001f, 0x80e4001f, 0x8000001e, // mul r31.xyz, r31, r30.x
        0x0000002b,                                     // endif
        0x02000001, 0x800f0800, 0x80e4001f,             // mov oC0, r31
    };
    result.insert(result.end(), std::begin(Output), std::end(Output));
    result.push_back(End);
    return result;
}

class Shaders {
public:
    explicit Shaders(bool lamp = false) : lamp_(lamp) {}
    void Reset()
    {
        for (const auto& [hash, shader] : patches_)
            if (shader) IDirect3DPixelShader9_Release(shader);
        patches_.clear();
        device_ = nullptr;
    }

    IDirect3DPixelShader9* Get(IDirect3DDevice9* device, IDirect3DPixelShader9* source, std::uint64_t hash, HRESULT& result)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        // A failed shader is tried again after a device reset.
        result = S_OK;
        auto [entry, inserted] = patches_.try_emplace(hash, nullptr);
        if (!inserted) return entry->second;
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
        const auto patched = Link(original, lamp_);
        result = patched.empty() ? D3DERR_INVALIDCALL : IDirect3DDevice9_CreatePixelShader(device, patched.data(), &entry->second);
        return SUCCEEDED(result) ? entry->second : nullptr;
    }

private:
    bool lamp_;
    std::unordered_map<std::uint64_t, IDirect3DPixelShader9*> patches_;
    IDirect3DDevice9* device_ = nullptr;
};

class Binding {
public:
    explicit Binding(const IDirect3DDevice9Vtbl& methods) : methods_(methods) {}
    ~Binding() { Restore(); }
    Binding(const Binding&) = delete;
    Binding& operator=(const Binding&) = delete;

    bool Apply(IDirect3DDevice9* device, IDirect3DPixelShader9* source, IDirect3DPixelShader9* patch,
        IDirect3DTexture9* depth, const Constants& constants, IDirect3DTexture9* atlas = nullptr)
    {
        const std::array<IDirect3DTexture9*, 2> textures{depth, atlas};
        count_ = atlas ? 2 : 1;
        for (unsigned slot = 0; slot < count_; ++slot) {
            for (std::size_t i = 0; i < SamplerStates.size(); ++i)
                if (FAILED(IDirect3DDevice9_GetSamplerState(device, Slots[slot], SamplerStates[i], &sampler_[slot][i]))) return false;
            if (FAILED(IDirect3DDevice9_GetTexture(device, Slots[slot], &textures_[slot]))) return false;
        }
        if (FAILED(IDirect3DDevice9_GetPixelShaderConstantF(device, FirstConstant, constants_[0].data(), constants_.size()))) return false;

        device_ = device;
        source_ = source;
        IDirect3DPixelShader9_AddRef(source);
        HRESULT result = S_OK;
        for (unsigned slot = 0; SUCCEEDED(result) && slot < count_; ++slot) {
            result = methods_.SetTexture(device, Slots[slot], reinterpret_cast<IDirect3DBaseTexture9*>(textures[slot]));
            for (std::size_t i = 0; SUCCEEDED(result) && i < SamplerStates.size(); ++i)
                result = IDirect3DDevice9_SetSamplerState(device, Slots[slot], SamplerStates[i], Values[i]);
        }
        if (SUCCEEDED(result))
            result = IDirect3DDevice9_SetPixelShaderConstantF(device, FirstConstant, constants[0].data(), constants.size());
        if (SUCCEEDED(result)) result = IDirect3DDevice9_SetPixelShader(device, patch);
        if (SUCCEEDED(result)) return true;
        Restore();
        return false;
    }

private:
    static constexpr DWORD Slots[] = {DepthSlot, LampSlot};
    static constexpr std::array SamplerStates = {D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER,
        D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_SRGBTEXTURE};
    static constexpr DWORD Values[] = {D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, FALSE};
    const IDirect3DDevice9Vtbl& methods_;
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DPixelShader9* source_ = nullptr;
    std::array<IDirect3DBaseTexture9*, 2> textures_{};
    std::array<std::array<DWORD, SamplerStates.size()>, 2> sampler_{};
    unsigned count_ = 0;
    Constants constants_{};

    void Restore()
    {
        if (device_) {
            IDirect3DDevice9_SetPixelShader(device_, source_);
            IDirect3DDevice9_SetPixelShaderConstantF(device_, FirstConstant, constants_[0].data(), constants_.size());
            for (unsigned slot = 0; slot < count_; ++slot) {
                for (std::size_t i = 0; i < SamplerStates.size(); ++i)
                    IDirect3DDevice9_SetSamplerState(device_, Slots[slot], SamplerStates[i], sampler_[slot][i]);
                methods_.SetTexture(device_, Slots[slot], textures_[slot]);
            }
            IDirect3DPixelShader9_Release(source_);
            device_ = nullptr;
        }
        for (auto*& texture : textures_) {
            if (texture) IDirect3DBaseTexture9_Release(texture);
            texture = nullptr;
        }
    }
};

} // namespace contact_shadows
