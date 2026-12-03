#pragma once

// A G-buffer on the side of FEAR's forward renderer. Sikkmod's ambient pass draws every opaque surface once, without
// blending, before the lights add up. A copy of its pixel shader also writes:
//   oC1 = (world normal * 0.5 + 0.5, 1)   right after Sikkmod turns the normal map's normal into world space with
//                                          three dp3 against the interpolated tangent frame
//   oC2 = (diffuse map's colour, mark)     right after the shader reads the diffuse map; the mark is 1 for the world,
//                                          SkinnedMark for a skinned model (characters, the arms and weapon in hand)
//   oC3 = (specular map's colour, gloss)   when scene reflections are on
// Alpha over 0.5 marks a written pixel; everything the ambient pass does not draw (sky, effects, translucency) stays 0.
// The indirect light and ambient occlusion read the normals and albedo there; the engine's own lighting is untouched.

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

#include "shader_bytecode.hpp"

namespace gbuffer {

// The albedo alpha of a skinned model's pixels; 8-bit alpha keeps it exactly (sRGB conversion leaves alpha alone)
constexpr float SkinnedMark = 0.75f;

constexpr DWORD RegisterType(DWORD token)
{
    return ((token >> 28) & 7) | ((token >> 8) & 0x18);
}

constexpr DWORD Register(DWORD type, DWORD index)
{
    return 0x80000000 | ((type & 7) << 28) | ((type & 0x18) << 8) | index;
}

// Sikkmod's opaque environment-mapped shader mixes its SSR into an already lit colour C as
// C + weight * (hit * Fresnel - C). Keep C (including its cubemap) when our pass is supplying the SSR.
// Only replace the mix if the scene fetch and the full arithmetic pattern are both recognizable.
inline std::size_t NativeReflectionMix(std::span<const DWORD> source, int sampler)
{
    constexpr DWORD Mad = 0x04000004, Mul = 0x03000005, TexLod = 0x0300005f;
    constexpr DWORD XYZ = 7 << 16, W = 8 << 16, Identity = 0xe4 << 16, SplatW = 0xff << 16, Negate = 1 << 24;
    std::size_t fetch = 0, mix = 0;
    for (std::size_t i = 1; shader_bytecode::TokenLength(source, i);) {
        const auto length = shader_bytecode::TokenLength(source, i);
        if (source[i] == TexLod && source[i + 3] == (Register(D3DSPR_SAMPLER, sampler) | Identity)) fetch = i;
        if (fetch && i - fetch <= 140 && i + 15 <= source.size() &&
            source[i] == Mul && source[i + 4] == Mad && source[i + 9] == Mad) {
            const DWORD base = Register(D3DSPR_TEMP, source[i + 10] & 0x7ff);
            const DWORD delta = Register(D3DSPR_TEMP, source[i + 5] & 0x7ff);
            if (source[i + 1] == (base | W | (1 << 20)) && source[i + 2] == (base | SplatW) &&
                source[i + 5] == (delta | XYZ) && source[i + 8] == (base | Identity | Negate) &&
                source[i + 10] == (base | XYZ) && source[i + 11] == (base | SplatW) &&
                source[i + 12] == (delta | Identity) && source[i + 13] == (base | Identity)) {
                if (mix) return 0;
                mix = i + 9;
            }
        }
        i += length;
    }
    return mix;
}

// defaultSpecular: the specular map bound is a white placeholder (see diagnostics.cpp GBufferDraw), so oC3 gets the
// default material as for a shader without a specular map
inline std::vector<DWORD> Link(std::span<const DWORD> source, const shader_bytecode::Metadata& material, float albedoMark,
    bool reflections, bool replaceNative = false, bool defaultSpecular = false)
{
    constexpr DWORD Version = 0xffff0300, End = 0xffff;
    if (source.size() < 2 || source[0] != Version || material.diffuseSampler < 0) return {};
    std::array<bool, 32> temps{};
    std::array<bool, 224> constants{};
    std::vector<std::size_t> instructions;
    std::size_t firstInstruction = 0, end = 0, diffuseSite = 0, specularSite = 0;
    int depth = 0;
    for (std::size_t offset = 1; offset < source.size();) {
        const DWORD token = source[offset];
        if (token == End) {
            end = offset;
            break;
        }
        const auto length = shader_bytecode::TokenLength(source, offset);
        if (!length) return {};
        const DWORD opcode = token & 0xffff;
        if (opcode == 0xfffe) {
            offset += length;
            continue;
        }
        const bool literal = opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI || opcode == D3DSIO_DEFB;
        const bool declaration = opcode == D3DSIO_DCL;
        if (!literal && !declaration) {
            if (!firstInstruction) firstInstruction = offset;
            instructions.push_back(offset);
        }
        if (opcode == D3DSIO_IF || opcode == D3DSIO_IFC || opcode == D3DSIO_LOOP || opcode == D3DSIO_REP) ++depth;
        if (opcode == D3DSIO_ENDIF || opcode == D3DSIO_ENDLOOP || opcode == D3DSIO_ENDREP) --depth;
        for (std::size_t p = declaration ? 2 : 1; p < (literal ? 2 : length); ++p) {
            const DWORD operand = source[offset + p];
            if (!(operand & 0x80000000)) continue;
            const DWORD type = RegisterType(operand), reg = operand & 0x7ff;
            if (type == D3DSPR_TEMP && reg < temps.size()) temps[reg] = true;
            if (type == D3DSPR_CONST && reg < constants.size()) constants[reg] = true;
            // The shader writes only oC0 so far; the G-buffer outputs are free
            if (type == D3DSPR_COLOROUT && reg != 0) return {};
        }
        if (opcode == D3DSIO_TEX && !(token & 0x00ff0000) && length == 4 && depth == 0 &&
            RegisterType(source[offset + 3]) == D3DSPR_SAMPLER && RegisterType(source[offset + 1]) == D3DSPR_TEMP) {
            const int sampler = int(source[offset + 3] & 0x7ff);
            if (!diffuseSite && sampler == material.diffuseSampler && ((source[offset + 1] >> 16) & 0x7) == 0x7)
                diffuseSite = offset;
            if (!specularSite && reflections && sampler == material.specularSampler) specularSite = offset;
        }
        offset += length;
    }
    if (!end || end + 1 != source.size() || !firstInstruction || !diffuseSite) return {};

    // The tangent frame: dp3 r.x, vT, n; dp3 r.y, vB, n; dp3 r.z, vN, n, one after another at the top level, the
    // three components in any order
    std::size_t frame = 0;
    for (std::size_t i = 0; i + 2 < instructions.size() && !frame; ++i) {
        bool match = true;
        DWORD dest = 0, normal = 0, masks = 0;
        for (unsigned k = 0; k < 3 && match; ++k) {
            const auto offset = instructions[i + k];
            const DWORD token = source[offset];
            if ((token & 0xffff) != D3DSIO_DP3 || ((token >> 24) & 0xf) != 3) {
                match = false;
                break;
            }
            const DWORD d = source[offset + 1], a = source[offset + 2], b = source[offset + 3];
            const DWORD mask = (d >> 16) & 0xf;
            match = RegisterType(d) == D3DSPR_TEMP && (mask == 1 || mask == 2 || mask == 4) && !(masks & mask) &&
                ((d >> 20) & 0xf) == 0 && RegisterType(a) == D3DSPR_INPUT && RegisterType(b) == D3DSPR_TEMP &&
                !(a & 0x2000) && !(b & 0x2000);
            masks |= mask;
            if (k == 0) {
                dest = d & 0x7ff;
                normal = b & 0x7ff;
            } else {
                match = match && (d & 0x7ff) == dest && (b & 0x7ff) == normal;
            }
        }
        if (match && masks == 0x7) frame = instructions[i + 2];
    }
    // Flow control must not wrap the frame: the outputs are written once, at the top level
    if (frame) {
        int level = 0;
        for (const auto offset : instructions) {
            if (offset == frame) break;
            const DWORD opcode = source[offset] & 0xffff;
            if (opcode == D3DSIO_IF || opcode == D3DSIO_IFC || opcode == D3DSIO_LOOP || opcode == D3DSIO_REP) ++level;
            if (opcode == D3DSIO_ENDIF || opcode == D3DSIO_ENDLOOP || opcode == D3DSIO_ENDREP) --level;
        }
        if (level) frame = 0;
    }
    if (!frame && (!reflections || material.depthSampler < 0)) return {};

    // A temporary dead after the frame: never used, or next touched by a full top-level write before any read
    const auto deadAfter = [&](DWORD candidate, std::size_t site) {
        if ((source[site + 1] & 0x7ff) == candidate) return false;
        int level = 0;
        for (std::size_t offset = site + shader_bytecode::TokenLength(source, site); offset < end;) {
            const auto length = shader_bytecode::TokenLength(source, offset);
            const DWORD opcode = source[offset] & 0xffff;
            if (opcode == D3DSIO_IF || opcode == D3DSIO_IFC || opcode == D3DSIO_LOOP || opcode == D3DSIO_REP) ++level;
            if (opcode == D3DSIO_ENDIF || opcode == D3DSIO_ENDLOOP || opcode == D3DSIO_ENDREP) --level;
            bool reads = false, writes = false, full = false;
            if (opcode != 0xfffe && opcode != D3DSIO_DCL && opcode != D3DSIO_DEF && opcode != D3DSIO_DEFI && opcode != D3DSIO_DEFB) {
                for (std::size_t p = 1; p < length; ++p) {
                    const DWORD operand = source[offset + p];
                    if (!(operand & 0x80000000) || RegisterType(operand) != D3DSPR_TEMP || (operand & 0x7ff) != candidate) continue;
                    const bool destination = p == 1 && opcode != D3DSIO_IF && opcode != D3DSIO_IFC && opcode != D3DSIO_BREAKC &&
                        opcode != D3DSIO_BREAKP && opcode != D3DSIO_TEXKILL && opcode != D3DSIO_REP && opcode != D3DSIO_LOOP;
                    if (destination) {
                        writes = true;
                        full = ((operand >> 16) & 0xf) == 0xf;
                    } else {
                        reads = true;
                    }
                }
            }
            if (reads) return false;
            if (writes) return full && level == 0;
            offset += length;
        }
        return true;
    };
    // Below r30, which contact shadows own (they never touch the ambient pass, but its copy may be noised)
    const auto scratch = [&](std::size_t site) {
        for (DWORD reg = 0; reg < 30; ++reg)
            if (!temps[reg] || deadAfter(reg, site)) return reg;
        for (DWORD reg = 30; reg < 32; ++reg)
            if (!temps[reg]) return reg;
        return DWORD{32};
    };
    const DWORD temp = frame ? scratch(frame) : 0;
    if (temp >= 32) return {};
    if (defaultSpecular) specularSite = 0;
    const bool fullSpecular = specularSite && ((source[specularSite + 1] >> 16) & 0xf) == 0xf;
    const DWORD specularTemp = specularSite && !fullSpecular ? scratch(specularSite) : 32;
    if (specularTemp >= 32 && !fullSpecular) specularSite = 0;
    const auto nativeMix = replaceNative && material.reflectionSceneSampler >= 0 ?
        NativeReflectionMix(source, material.reflectionSceneSampler) : 0;
    const bool useSpecular = reflections && (material.reflectionSceneSampler < 0 || nativeMix);
    DWORD constant = 199;
    while (constant > 0 && constants[constant]) --constant;
    if (!constant) return {};
    DWORD defaultMaterial = constant;
    if (reflections && !specularSite && useSpecular) {
        constants[constant] = true;
        for (defaultMaterial = 199; defaultMaterial && constants[defaultMaterial]; --defaultMaterial) {}
        if (!defaultMaterial) return {};
    }

    const DWORD diffuseDest = source[diffuseSite + 1] & 0x7ff;
    constexpr DWORD Identity = 0xe4 << 16, X = 0x00 << 16, Y = 0x55 << 16, Z = 0xaa << 16, W = 0xff << 16;
    const DWORD half = Register(D3DSPR_CONST, constant);
    const DWORD normalOut = Register(D3DSPR_COLOROUT, 1), albedoOut = Register(D3DSPR_COLOROUT, 2);
    const DWORD specularOut = Register(D3DSPR_COLOROUT, 3);

    std::vector<DWORD> out(source.begin(), source.begin() + firstInstruction);
    float literal[4] = {0.5f, 1.0f, albedoMark, 0.0f};
    DWORD bits[4];
    std::memcpy(bits, literal, sizeof(bits));
    out.insert(out.end(), {0x05000051, Register(D3DSPR_CONST, constant) | 0x000f0000, bits[0], bits[1], bits[2], bits[3]});
    if (defaultMaterial != constant) {
        const float fallback[4] = {0.20f, 0.20f, 0.20f, 0.15f};
        std::memcpy(bits, fallback, sizeof(bits));
        out.insert(out.end(), {0x05000051, Register(D3DSPR_CONST, defaultMaterial) | 0x000f0000,
            bits[0], bits[1], bits[2], bits[3]});
    }
    for (std::size_t offset = firstInstruction; offset < end;) {
        const auto length = shader_bytecode::TokenLength(source, offset);
        if (offset != nativeMix) out.insert(out.end(), source.begin() + offset, source.begin() + offset + length);
        if (offset == frame) {
            const DWORD frameDest = source[frame + 1] & 0x7ff;
            const DWORD t = Register(D3DSPR_TEMP, temp);
            out.insert(out.end(), {
                0x02000024, t | (0x7 << 16), Register(D3DSPR_TEMP, frameDest) | Identity,            // nrm t.xyz, frame
                0x04000004, normalOut | (0x7 << 16), t | Identity, half | X, half | X,               // mad oC1.xyz, t, .5, .5
                0x02000001, normalOut | (0x8 << 16), half | Y,                                       // mov oC1.w, 1
            });
        }
        if (offset == diffuseSite) {
            out.insert(out.end(), {
                0x02000001, albedoOut | (0x7 << 16), Register(D3DSPR_TEMP, diffuseDest) | Identity,  // mov oC2.xyz, diffuse
                0x02000001, albedoOut | (0x8 << 16), half | Z,                                       // mov oC2.w, mark
            });
            if (!frame) out.insert(out.end(), {0x02000001, normalOut | 0x000f0000, half | W});
            if (reflections && (!useSpecular || !specularSite)) {
                const DWORD value = useSpecular ? Register(D3DSPR_CONST, defaultMaterial) | Identity : half | W;
                out.insert(out.end(), {0x02000001, specularOut | 0x000f0000, value});
            }
        }
        if (offset == specularSite && useSpecular) {
            const DWORD reg = fullSpecular ? source[offset + 1] & 0x7ff : specularTemp;
            const DWORD sampled = Register(D3DSPR_TEMP, reg);
            if (!fullSpecular)
                out.insert(out.end(), {source[offset], sampled | 0x000f0000, source[offset + 2], source[offset + 3]});
            out.insert(out.end(), {0x02000001, specularOut | 0x000f0000, sampled | Identity});
        }
        offset += length;
    }
    out.push_back(End);
    return out;
}

class Shaders {
public:
    void Reset()
    {
        for (const auto& [hash, shader] : patches_)
            if (shader) IDirect3DPixelShader9_Release(shader);
        patches_.clear();
        device_ = nullptr;
    }

    // A skinned model's draw gets its own copy, which marks its albedo with SkinnedMark
    IDirect3DPixelShader9* Get(IDirect3DDevice9* device, IDirect3DPixelShader9* source, const shader_bytecode::Metadata& metadata,
        bool skinned, bool reflections, bool replaceNative, bool defaultSpecular = false)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        auto [entry, inserted] = patches_.try_emplace(std::tuple{metadata.hash, skinned, reflections, replaceNative, defaultSpecular},
            nullptr);
        if (!inserted) return entry->second;
        UINT size = 0;
        if (FAILED(IDirect3DPixelShader9_GetFunction(source, nullptr, &size)) || !size || size > 65536 || size % sizeof(DWORD))
            return nullptr;
        std::vector<DWORD> original(size / sizeof(DWORD));
        if (FAILED(IDirect3DPixelShader9_GetFunction(source, original.data(), &size))) return nullptr;
        const auto patched = Link(original, metadata, skinned ? SkinnedMark : 1.0f, reflections, replaceNative, defaultSpecular);
        if (patched.empty() || FAILED(IDirect3DDevice9_CreatePixelShader(device, patched.data(), &entry->second)))
            entry->second = nullptr;
        return entry->second;
    }

private:
    std::map<std::tuple<std::uint64_t, bool, bool, bool, bool>, IDirect3DPixelShader9*> patches_;
    IDirect3DDevice9* device_ = nullptr;
};

} // namespace gbuffer
