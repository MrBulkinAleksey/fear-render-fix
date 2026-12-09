#pragma once

#include <cstdint>
#include <cstring>
#include <iterator>
#include <span>

namespace shader_bytecode {

// Hash of the pixel shader tokens with compiler comments removed.
// Sikkmod v3, Shaders/internal/ShadowBlur_BlurBuffer.fxo, Translucent/Blur.
constexpr std::uint64_t SikkmodShadowBlur = 0x5a334d45dbd7f6be;
// Sikkmod v3 depth-writing vertex shaders from rigid/solid/specular_{bump,alphatest_bump}.fxo.
constexpr std::uint64_t SikkmodBumpDepth = 0xd727774dec97ffb7;
constexpr std::uint64_t SikkmodAlphaTestDepth = 0xbdfa437f728c65e8;

// Sikkmod v3 rigid/solid/sky.fxo and skybox.fxo.
constexpr std::uint64_t SikkmodSky = 0xd27b55c3ff8cc1d2;
constexpr std::uint64_t SikkmodSkybox = 0xe86cb595fcd5831f;

constexpr bool SikkmodSkyMaterial(std::uint64_t hash)
{
    return hash == SikkmodSky || hash == SikkmodSkybox;
}

struct Metadata {
    std::uint64_t hash = 0;
    int depthSampler = -1;
    int screenRes = -1;
    int nearPlane = -1;
    int farPlane = -1;
    int objectToClip = -1;
    int objectToWorld = -1;
    int objectSpaceLight = -1;
    int inverseLightRadius = -1;
    bool fillLight = false;
    int lightColor = -1;
    bool lightColorLinear = false;
    int spotSampler = -1;
    int cubeSampler = -1;
    int spotProjection = -1;
    int cubeProjection = -1;
    int spotNear = -1;
    int reflectionSceneSampler = -1;
    std::uint16_t materialSamplers = 0;
    std::uint16_t textureSamplers = 0; // every material texture, the mip bias's slots
    int diffuseSampler = -1;
    int emissiveSampler = -1;
    int normalSampler = -1;
    int specularSampler = -1;
    bool skinned = false; // a vertex shader with bones (mModelObjectNodes): characters, the arms and weapon in hand
    int bones = -1;       // mModelObjectNodes' first register and how many it takes (3 a bone, rows of a 3x4 matrix)
    int boneRegisters = 0;

    bool depthEncodeRG = false;
    bool depthEncodeBA = false;
    bool nativeGBuffer = false; // pixel shader writes oC1 (world normal) natively without bytecode patching
    int samplerCount = 0;       // total sampler entries in CTAB (ShadowBlur has only sDepthMapSampler)
    std::uint16_t usedSamplers = 0; // sampler slots declared in CTAB or dcl instructions
    bool sky = false;           // standalone sky.fx or skybox.fx
    bool skybox = false;        // standalone cubemap skybox.fx
    bool controlMap = false;    // sControlMapSampler (F.E.A.R.'s flat scrolling sky cloud layer)
};

constexpr bool IsSkyMaterial(const Metadata& m)
{
    return SikkmodSkyMaterial(m.hash) || m.sky;
}

constexpr bool IsSkyboxMaterial(const Metadata& m)
{
    return m.hash == SikkmodSkybox || m.skybox;
}

constexpr bool IsShadowBlur(const Metadata& m)
{
    return m.hash == SikkmodShadowBlur ||
        (m.depthSampler >= 0 && m.screenRes >= 0 && m.diffuseSampler < 0 && !m.nativeGBuffer && m.samplerCount == 1);
}

template <typename Integral>
Integral ReadValue(const char* bytes)
{
    Integral result;
    std::memcpy(&result, bytes, sizeof(result));
    return result;
}

inline void ReadConstants(std::span<const std::uint32_t> comment, Metadata& result)
{
    constexpr std::uint32_t Ctab = 0x42415443;
    constexpr unsigned HeaderSize = 28;
    constexpr unsigned EntrySize = 20;
    if (comment.size_bytes() < sizeof(Ctab) + HeaderSize || comment[0] != Ctab) return;

    const auto* table = reinterpret_cast<const char*>(comment.data() + 1);
    const std::size_t size = comment.size_bytes() - sizeof(Ctab);
    const auto count = ReadValue<std::uint32_t>(table + 12);
    const auto offset = ReadValue<std::uint32_t>(table + 16);
    if (ReadValue<std::uint32_t>(table) != HeaderSize || offset < HeaderSize || offset > size ||
        count > (size - offset) / EntrySize) return;

    int lastFrameSampler = -1;
    bool environmentMask = false;
    for (unsigned i = 0; i < count; ++i) {
        const char* entry = table + offset + i * EntrySize;
        const auto nameOffset = ReadValue<std::uint32_t>(entry);
        if (nameOffset >= size || !std::memchr(table + nameOffset, '\0', size - nameOffset)) continue;

        const char* name = table + nameOffset;
        const auto registerSet = ReadValue<std::uint16_t>(entry + 4);
        const auto slot = ReadValue<std::uint16_t>(entry + 6);
        const auto registerCount = ReadValue<std::uint16_t>(entry + 8);
        if (registerSet == 3 && slot < 16 && registerCount == 1) {
            result.usedSamplers |= std::uint16_t(1u << slot);
            ++result.samplerCount;
            if (!std::strcmp(name, "sDepthMapSampler")) result.depthSampler = slot;
            if (!std::strcmp(name, "sDiffuseMapSampler")) result.diffuseSampler = slot;
            if (!std::strcmp(name, "sEmissiveMapSampler")) result.emissiveSampler = slot;
            if (!std::strcmp(name, "sNormalMapSampler")) result.normalSampler = slot;
            if (!std::strcmp(name, "sSpecularMapSampler")) result.specularSampler = slot;
            if (!std::strcmp(name, "sSpotProjector_LightMapSampler")) result.spotSampler = slot;
            if (!std::strcmp(name, "sCubeProjector_LightMapSampler")) result.cubeSampler = slot;
            if (!std::strcmp(name, "sLastFrameMapSampler") || !std::strcmp(name, "sScreenLastFrameMapSampler"))
                lastFrameSampler = slot;
            if (!std::strcmp(name, "sEnvironmentMapMaskSampler")) environmentMask = true;
            if (!std::strcmp(name, "sDepth_EncodeMapRGSampler")) result.depthEncodeRG = true;
            if (!std::strcmp(name, "sDepth_EncodeMapBASampler")) result.depthEncodeBA = true;
            if (!std::strcmp(name, "sSkyMapSampler")) result.sky = true;
            if (!std::strcmp(name, "sSkyboxMapSampler")) {
                result.sky = true;
                result.skybox = true;
            }
            if (!std::strcmp(name, "sControlMapSampler")) result.controlMap = true;
            constexpr const char* materialSamplers[] = {
                "sNormalMapSampler", "sDetailNormalMapSampler", "sNormalMapDetailSampler",
                "sFabricNormalMapSampler", "sTerrainNormalMapSampler", "sTerrainDetailNormalMapSampler",
                "sSpecularMapSampler", "sSpecularMapDetailSampler", "sTerrainSpecularMapSampler"
            };
            constexpr const char* textureSamplers[] = {
                "sDiffuseMapSampler", "sTerrainDiffuseMapSampler", "sEmissiveMapSampler", "sEnvironmentMapMaskSampler",
                "sReflectionMapMaskSampler", "sBlendMapSampler", "sAnisotropyMapSampler", "sRoughnessMapSampler",
                "sRimMapSampler", "sTintMapSampler"
            };
            for (const char* texture : textureSamplers) {
                if (!std::strcmp(name, texture)) {
                    result.textureSamplers |= std::uint16_t(1u << slot);
                    break;
                }
            }
            for (const char* material : materialSamplers) {
                if (!std::strcmp(name, material)) {
                    result.materialSamplers |= std::uint16_t(1u << slot);
                    result.textureSamplers |= std::uint16_t(1u << slot);
                    break;
                }
            }
        } else if (registerSet == 2 && slot < 224 && registerCount == 1) {
            if (!std::strcmp(name, "vScene_ScreenRes")) result.screenRes = slot;
            if (!std::strcmp(name, "fScene_NearZ")) result.nearPlane = slot;
            if (!std::strcmp(name, "fScene_FarZ")) result.farPlane = slot;
            if (!std::strcmp(name, "fInvLightRadius")) result.inverseLightRadius = slot;
            if (!std::strcmp(name, "vObjectLightColor")) result.lightColor = slot;
        } else if (registerSet == 2 && slot + registerCount <= 256) {
            if (registerCount == 4 && !std::strcmp(name, "mObjectToClip")) result.objectToClip = slot;
            if (registerCount == 3 && !std::strcmp(name, "mObjectToWorld")) result.objectToWorld = slot;
        }
        if (registerSet == 2 && !std::strcmp(name, "mModelObjectNodes")) {
            result.skinned = true;
            if (slot + registerCount <= 256) {
                result.bones = slot;
                result.boneRegisters = registerCount;
            }
        }
        if (registerSet == 2 && slot < 256 && registerCount == 1 && !std::strcmp(name, "vObjectSpaceLightPos"))
            result.objectSpaceLight = slot;
        if (registerSet == 2 && slot + registerCount <= 256) {
            if (!std::strcmp(name, "vObjectFillLightColor")) result.fillLight = true;
            if (registerCount == 4 && !std::strcmp(name, "mSpotProjector_LightTransform")) result.spotProjection = slot;
            if (registerCount == 3 && !std::strcmp(name, "mCubeProjector_LightTransform")) result.cubeProjection = slot;
            if (registerCount == 1 && !std::strcmp(name, "vSpotProjector_ClipNear")) result.spotNear = slot;
        }
    }
    if (environmentMask && result.depthSampler >= 0) result.reflectionSceneSampler = lastFrameSampler;
}

// Sikkmod's light colours can be inputs to a D3DX preshader. Record the fill-light input and match the RGB
// multiply in the FXLC block to find the constant the direct-light pixel shader actually reads.
inline int ReadPreshaderLighting(std::span<const std::uint32_t> comment, Metadata& metadata)
{
    constexpr std::uint32_t Pres = 0x53455250, Ctab = 0x42415443, Fxlc = 0x434c5846;
    if (comment.size() < 3 || comment[0] != Pres) return -1;
    Metadata inputs;
    int output = -1;
    for (std::size_t offset = 2; offset < comment.size();) {
        const auto token = comment[offset++];
        const std::size_t length = (token >> 16) & 0x7fff;
        if ((token & 0xffff) != 0xfffe || !length || length > comment.size() - offset) break;
        const auto block = comment.subspan(offset, length);
        offset += length;
        if (block[0] == Ctab) {
            ReadConstants(block, inputs);
            metadata.fillLight |= inputs.fillLight;
        }
        if (block[0] != Fxlc) continue;

        // mul cN.xyz, r1.x, r3.xyz, with no array addressing on those operands
        constexpr std::uint32_t prefix[] = {0xa0500003, 2, 0, 7, 4, 0, 7, 12, 0, 4};
        for (std::size_t i = 2; i + std::size(prefix) < block.size(); ++i) {
            if (std::memcmp(block.data() + i, prefix, sizeof(prefix)) != 0) continue;
            const auto component = block[i + std::size(prefix)];
            if (output >= 0 || component % 4 || component / 4 >= 224) return -1;
            output = static_cast<int>(component / 4);
        }
    }
    return inputs.lightColor >= 0 ? output : -1;
}

// Tokens of the instruction or comment at shader[offset], its own token included, or 0 past the end. Shader model 1
// leaves the length bits of an instruction empty: its parameters are the following tokens with bit 31 set, except the
// four literal values of a def, which can be any float.
template <typename Token>
std::size_t TokenLength(std::span<const Token> shader, std::size_t offset)
{
    const auto token = shader[offset];
    std::size_t length;
    if ((token & 0xffff) == 0xfffe) length = 1 + ((token >> 16) & 0x7fff);
    else if ((shader[0] & 0xff00) >= 0x0200) length = 1 + ((token >> 24) & 0xf);
    else if ((token & 0xffff) == 0x51) length = 6;
    else for (length = 1; offset + length < shader.size() && (shader[offset + length] & 0x80000000); ++length) {}
    return length < shader.size() - offset ? length : 0;
}

inline Metadata Inspect(std::span<const std::uint32_t> shader)
{
    if (shader.empty()) return {};
    // Every pixel and vertex shader model from 1.0 to 3.0
    const auto type = shader[0] >> 16, major = (shader[0] >> 8) & 0xff;
    if ((type != 0xfffe && type != 0xffff) || major < 1 || major > 3) return {};

    Metadata result;
    int preshaderColor = -1;
    std::uint64_t hash = 14695981039346656037ull;
    const auto hashWord = [&hash](std::uint32_t word) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            hash ^= (word >> shift) & 0xff;
            hash *= 1099511628211ull;
        }
    };
    hashWord(shader[0]);

    for (std::size_t offset = 1; offset < shader.size();) {
        const auto token = shader[offset];
        if (token == 0xffff) {
            hashWord(token);
            result.hash = hash;
            if (hash == SikkmodShadowBlur && result.depthSampler < 0) result.depthSampler = 0;
            if (result.inverseLightRadius >= 0 && result.lightColor < 0 && preshaderColor >= 0) {
                result.lightColor = preshaderColor;
                result.lightColorLinear = true;
            }
            return result;
        }
        const auto length = TokenLength(shader, offset);
        if (!length) return {};
        if ((token & 0xffff) == 0xfffe) {
            const auto comment = shader.subspan(offset + 1, length - 1);
            ReadConstants(comment, result);
            if (type == 0xffff) {
                const int color = ReadPreshaderLighting(comment, result);
                if (color >= 0) preshaderColor = color;
            }
        } else {
            const auto opcode = token & 0xffff;
            if (type == 0xffff && opcode == 0x1f && length >= 3) {
                const auto dest = shader[offset + 2];
                const auto regType = ((dest >> 28) & 7u) | ((dest >> 8) & 0x18u);
                if (regType == 10u && (dest & 0x7ffu) < 16u)
                    result.usedSamplers |= std::uint16_t(1u << (dest & 0x7ffu));
            }
            if (type == 0xffff && length >= 2 && opcode != 0 && opcode != 0x1f && opcode != 0x51 &&
                opcode != 0x52 && opcode != 0x53) {
                const auto dest = shader[offset + 1];
                const auto regType = ((dest >> 28) & 7u) | ((dest >> 8) & 0x18u);
                if (regType == 8u && (dest & 0x7ffu) == 1u) result.nativeGBuffer = true;
            }
            for (auto word : shader.subspan(offset, length)) hashWord(word);
        }
        offset += length;
    }
    return {};
}

// Calls visit(name, registerSet, slot, registerCount) for every entry of the shader's constant table
template <typename Visit>
void ForEachConstant(std::span<const std::uint32_t> shader, Visit&& visit)
{
    constexpr std::uint32_t Ctab = 0x42415443;
    constexpr unsigned HeaderSize = 28;
    constexpr unsigned EntrySize = 20;
    for (std::size_t offset = 1; offset < shader.size();) {
        const auto token = shader[offset];
        if (token == 0xffff) return;
        const bool comment = (token & 0xffff) == 0xfffe;
        const auto length = TokenLength(shader, offset);
        if (!length) return;
        const auto block = shader.subspan(offset + 1, length - 1);
        offset += length;
        if (!comment || block.size_bytes() < sizeof(Ctab) + HeaderSize || block[0] != Ctab) continue;

        const auto* table = reinterpret_cast<const char*>(block.data() + 1);
        const std::size_t size = block.size_bytes() - sizeof(Ctab);
        const auto count = ReadValue<std::uint32_t>(table + 12);
        const auto entries = ReadValue<std::uint32_t>(table + 16);
        if (ReadValue<std::uint32_t>(table) != HeaderSize || entries < HeaderSize || entries > size ||
            count > (size - entries) / EntrySize) return;
        for (unsigned i = 0; i < count; ++i) {
            const char* entry = table + entries + i * EntrySize;
            const auto nameOffset = ReadValue<std::uint32_t>(entry);
            if (nameOffset >= size || !std::memchr(table + nameOffset, '\0', size - nameOffset)) continue;
            visit(table + nameOffset, ReadValue<std::uint16_t>(entry + 4), ReadValue<std::uint16_t>(entry + 6),
                ReadValue<std::uint16_t>(entry + 8));
        }
        return;
    }
}

} // namespace shader_bytecode
