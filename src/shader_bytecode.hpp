#pragma once

#include <cstdint>
#include <cstring>
#include <span>

namespace shader_bytecode {

// Hash of the pixel shader tokens with compiler comments removed.
// Sikkmod v3, Shaders/internal/ShadowBlur_BlurBuffer.fxo, Translucent/Blur.
constexpr std::uint64_t SikkmodShadowBlur = 0x5a334d45dbd7f6be;
// Sikkmod v3 depth-writing vertex shaders from rigid/solid/specular_{bump,alphatest_bump}.fxo.
constexpr std::uint64_t SikkmodBumpDepth = 0xd727774dec97ffb7;
constexpr std::uint64_t SikkmodAlphaTestDepth = 0xbdfa437f728c65e8;
// Pixel shader of the fixed-function, depth-tested multiply decal draw observed in the Steam campaign.
constexpr std::uint64_t ProjectedMultiplyDecal = 0x7dd956ce328313e8;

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
    int reflectionSceneSampler = -1;
    std::uint16_t materialSamplers = 0;
    bool depthEncodeRG = false;
    bool depthEncodeBA = false;
};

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
            if (!std::strcmp(name, "sDepthMapSampler")) result.depthSampler = slot;
            if (!std::strcmp(name, "sLastFrameMapSampler")) lastFrameSampler = slot;
            if (!std::strcmp(name, "sEnvironmentMapMaskSampler")) environmentMask = true;
            if (!std::strcmp(name, "sDepth_EncodeMapRGSampler")) result.depthEncodeRG = true;
            if (!std::strcmp(name, "sDepth_EncodeMapBASampler")) result.depthEncodeBA = true;
            constexpr const char* materialSamplers[] = {
                "sNormalMapSampler", "sDetailNormalMapSampler", "sNormalMapDetailSampler",
                "sFabricNormalMapSampler", "sTerrainNormalMapSampler", "sTerrainDetailNormalMapSampler",
                "sSpecularMapSampler", "sSpecularMapDetailSampler", "sTerrainSpecularMapSampler"
            };
            for (const char* material : materialSamplers) {
                if (!std::strcmp(name, material)) {
                    result.materialSamplers |= std::uint16_t(1u << slot);
                    break;
                }
            }
        } else if (registerSet == 2 && slot < 224 && registerCount == 1) {
            if (!std::strcmp(name, "vScene_ScreenRes")) result.screenRes = slot;
            if (!std::strcmp(name, "fScene_NearZ")) result.nearPlane = slot;
            if (!std::strcmp(name, "fScene_FarZ")) result.farPlane = slot;
            if (!std::strcmp(name, "fInvLightRadius")) result.inverseLightRadius = slot;
        } else if (registerSet == 2 && slot + registerCount <= 256) {
            if (registerCount == 4 && !std::strcmp(name, "mObjectToClip")) result.objectToClip = slot;
            if (registerCount == 3 && !std::strcmp(name, "mObjectToWorld")) result.objectToWorld = slot;
        }
        if (registerSet == 2 && slot < 256 && registerCount == 1 && !std::strcmp(name, "vObjectSpaceLightPos"))
            result.objectSpaceLight = slot;
    }
    if (environmentMask && result.depthSampler >= 0) result.reflectionSceneSampler = lastFrameSampler;
}

inline Metadata Inspect(std::span<const std::uint32_t> shader)
{
    if (shader.empty()) return {};
    const auto version = shader[0] & 0xfffeffff;
    if (version != 0xfffe0200 && version != 0xfffe0300) return {};

    Metadata result;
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
            return result;
        }
        const bool comment = (token & 0xffff) == 0xfffe;
        const auto length = comment ? (token >> 16) & 0x7fff : (token >> 24) & 0xf;
        if (length >= shader.size() - offset) return {};
        if (comment) {
            ReadConstants(shader.subspan(offset + 1, length), result);
        } else {
            for (auto word : shader.subspan(offset, 1 + length)) hashWord(word);
        }
        offset += 1 + length;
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
        const auto length = comment ? (token >> 16) & 0x7fff : (token >> 24) & 0xf;
        if (length >= shader.size() - offset) return;
        const auto block = shader.subspan(offset + 1, length);
        offset += 1 + length;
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
