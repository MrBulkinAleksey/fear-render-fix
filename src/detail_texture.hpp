#pragma once

// FusionFix's detail textures for Sikkmod's materials: a fine grain the diffuse and normal maps lack up close. The
// detail texture is tiled noise: height in blue around 0.5, its slopes in red and green. Each mip is the average of
// the one above, so the grain fades to flat grey and leaves distant surfaces alone.
//
// A copy of every scene shader that reads sDiffuseMapSampler (and sNormalMapSampler) with a plain texld outside flow
// control reads the detail texture at the same coordinates times a tiling, right after:
//   diffuse.rgb *= 1 + (height - 0.5) * 2 * albedo          normal.xy += (slopes - 0.5) * bumps
// in every lighting pass of the material (ambient, fill and each light), so all of its light gets the same grain.
// The copy keeps the constant table, so the later passes (contact shadows, temporal noise) still recognise it.

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "material_snippets_bytecode.hpp"
#include "shader_bytecode.hpp"

namespace detail_texture {

constexpr int Size = 256;

// The levels, largest first, as A8R8G8B8 (FusionFix's MakeDetailLevels): white noise blurred at four sizes, which
// unlike value noise shows no grid, normalised, as height; its central differences as slopes
inline std::vector<std::vector<std::uint32_t>> MakeLevels()
{
    constexpr int N = Size;
    std::vector<float> sum(N * N, 0.0f), noise(N * N), blurred(N * N);
    std::uint32_t state = 0x9E3779B9u;
    const auto next = [&state]() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return static_cast<float>(state / 4294967296.0);
    };
    const auto normalize = [](std::vector<float>& v) {
        double mean = 0.0, variance = 0.0;
        for (const auto x : v) mean += x;
        mean /= double(v.size());
        for (const auto x : v) variance += (x - mean) * (x - mean);
        const double deviation = std::sqrt(variance / double(v.size()));
        for (auto& x : v) x = static_cast<float>((x - mean) / deviation);
    };
    constexpr std::pair<float, float> octaves[] = {{0.7f, 0.2f}, {1.4f, 0.3f}, {2.8f, 0.3f}, {5.6f, 0.2f}};
    for (const auto [sigma, weight] : octaves) {
        for (auto& x : noise) x = next();
        const int r = static_cast<int>(std::ceil(sigma * 3.0f));
        std::vector<float> kernel(2 * r + 1);
        float kernelSum = 0.0f;
        for (int i = -r; i <= r; ++i) kernelSum += kernel[i + r] = std::exp(-0.5f * (i / sigma) * (i / sigma));
        for (auto& k : kernel) k /= kernelSum;
        // Gaussian blur, rows then columns, wrapping around so that the texture tiles
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x) {
                float acc = 0.0f;
                for (int i = -r; i <= r; ++i) acc += kernel[i + r] * noise[y * N + (x + i + N) % N];
                blurred[y * N + x] = acc;
            }
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x) {
                float acc = 0.0f;
                for (int i = -r; i <= r; ++i) acc += kernel[i + r] * blurred[((y + i + N) % N) * N + x];
                noise[y * N + x] = acc;
            }
        normalize(noise);
        for (int i = 0; i < N * N; ++i) sum[i] += weight * noise[i];
    }
    normalize(sum);
    std::vector<float> height(N * N);
    for (int i = 0; i < N * N; ++i) height[i] = std::clamp(0.5f + sum[i] * 0.18f, 0.0f, 1.0f);

    std::vector<std::vector<float>> levels(1, std::vector<float>(N * N * 3));
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            const float dx = height[y * N + (x + 1) % N] - height[y * N + (x + N - 1) % N];
            const float dy = height[((y + 1) % N) * N + x] - height[((y + N - 1) % N) * N + x];
            auto* texel = &levels[0][(y * N + x) * 3];
            texel[0] = std::clamp(0.5f - dx, 0.0f, 1.0f);
            texel[1] = std::clamp(0.5f - dy, 0.0f, 1.0f);
            texel[2] = height[y * N + x];
        }
    for (int size = N / 2; size >= 1; size /= 2) {
        const auto& above = levels.back();
        std::vector<float> level(size * size * 3);
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
                for (int c = 0; c < 3; ++c) {
                    const auto at = [&](int ax, int ay) { return above[(ay * size * 2 + ax) * 3 + c]; };
                    level[(y * size + x) * 3 + c] =
                        0.25f * (at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1));
                }
        levels.push_back(std::move(level));
    }
    std::vector<std::vector<std::uint32_t>> out;
    for (const auto& level : levels) {
        std::vector<std::uint32_t> texels(level.size() / 3);
        for (std::size_t i = 0; i < texels.size(); ++i) {
            const auto byte = [&](int c) {
                return static_cast<std::uint32_t>(std::lround(std::clamp(level[i * 3 + c], 0.0f, 1.0f) * 255.0f));
            };
            texels[i] = 0xFF000000u | (byte(0) << 16) | (byte(1) << 8) | byte(2);
        }
        out.push_back(std::move(texels));
    }
    return out;
}

struct Settings {
    float tiling = 8.0f;   // detail repeats per 512 texels of the diffuse map
    float albedo = 0.3f;   // the grain's share of the diffuse colour
    float bumps = 0.75f;   // the grain's share of the normal
    // From a texture's scores to the grain's strength, measured on FEAR's own textures (fine contrast mostly
    // 0.02-0.08, normal lean 0.01-0.15): none below the low end, all of it above the high end, never under the floor
    float colourLow = 0.015f, colourHigh = 0.06f;
    float bumpsLow = 0.03f, bumpsHigh = 0.15f;
    float floor = 0.5f;
    // A shiny material (plastic, paint, metal) keeps only a little, down to the shiny share. Shiny is a high gloss
    // (the specular map's mean alpha) with a visible highlight (its mean light over the level threshold), or a bright
    // highlight alone. FEAR's concrete can carry a gloss of 0.88 under a light of 0.09: high gloss alone is no shine.
    float glossLow = 0.35f, glossHigh = 0.65f;
    float shineLow = 0.3f, shineHigh = 0.5f;
    float levelLow = 0.08f, levelHigh = 0.2f;
    float shiny = 0.15f; // the share of the grain a fully shiny material keeps: metal just slightly rough
    // The grain's relief catches any highlight: it fades out by the specular map's mean light alone, from much lower
    // than the colour's (FEAR's concrete has 0.07-0.14, a glossy painted cabinet 0.23)
    float reliefLow = 0.12f, reliefHigh = 0.25f;
    float reliefMin = 0.1f; // the share of the relief every surface keeps: metal and paint just slightly rough
    float detailedKeep = 0.15f; // the share of the grain a material with fully detailed maps of its own keeps
};

// Sikkmod's glass shaders (rigid and skeletal glass*.fxo) read the diffuse map as roughness: no grain on glass
inline bool Glass(std::uint64_t hash)
{
    constexpr std::uint64_t glass[] = {0x04fa916ab65cb7c0, 0x0af1e20142d37bbe, 0x238db7f2847973b4, 0x4dc5fb85cb26dcde,
        0x4fd94f3245ee0f62, 0x5451cf51ea70471c, 0x5938c5e88baa401d, 0x702aeb93ac07a7ce, 0x72a3f18c8a8dcc13,
        0x8116e4d19eb9bdc2, 0x83b52a42316d0ada, 0x8a67b8d27404cfbe, 0x8b68ae3188696484, 0x8f2edf11fee5eb61,
        0x9458869a3d4a7c34, 0xa5ad5225e4d757d7, 0xaf09dc1629bebc3d, 0xc01b669cfd93c245, 0xda6a89284e33208c,
        0xe20a88f5fad08da4, 0xe481449ad64e3151, 0xf342543977c31a43, 0xfde0b9ccf4d777c5, 0xffa5acd5f044c358};
    return std::find(std::begin(glass), std::end(glass), hash) != std::end(glass);
}

struct Patched {
    std::vector<DWORD> tokens;
    DWORD sampler = 0;
    std::array<DWORD, 4> constants{}; // set per draw: tiling and grain, bumps, diffuse size, specular AA
    unsigned diffuseSites = 0, normalSites = 0, bicubicSites = 0, specularSites = 0;
};

constexpr DWORD RegisterType(DWORD token)
{
    return ((token >> 28) & 7) | ((token >> 8) & 0x18);
}

constexpr DWORD Register(DWORD type, DWORD index)
{
    return 0x80000000 | ((type & 7) << 28) | ((type & 0x18) << 8) | index;
}

// The constants of a draw (Patched::constant, four of them): the grain at strength (0-1) of the settings' albedo and
// bumps; the diffuse map's size for the bicubic filter (a huge size turns it off); specular AA strength and limit
inline std::array<float, 16> Constants(const Settings& settings, float strength, float relief, float width, float height,
    bool bicubic, float antialias, float antialiasLimit)
{
    const float albedo = settings.albedo * strength, bumps = settings.bumps * strength * relief;
    // The grain follows the diffuse map's own texels: its tiling is per 512 texels, so a large or stretched texture
    // gets as many grains per texel as a 512 one, and the grain stays finer than the texture's pattern up close
    const float texels = std::max(width, height);
    const float tiling = settings.tiling * (texels >= 1 ? texels / 512.0f : 1.0f);
    if (!bicubic || width < 1 || height < 1) width = height = 1.0e6f;
    return {tiling, 2 * albedo, 1 - albedo, 0, bumps, -0.5f * bumps, 0, 0,
        width, height, 1 / width, 1 / height, antialias, antialiasLimit, 0, 0};
}

namespace splice {

constexpr DWORD End = 0xffff;

// The tokens of a snippet, its registers renumbered: temporaries by temps, v0 to coordinates and v1 to value (both
// temporaries), oC0 to value, c to literals or parameters, s0 and s1 to the host's samplers
struct Mapping {
    const DWORD* temps = nullptr;
    DWORD coordinates = 0, value = 0;
    std::array<int, 16> constants{}; // snippet constant -> host constant, -1 none
    DWORD samplers[2]{};
};

inline unsigned Temporaries(std::span<const std::uint32_t> code)
{
    unsigned count = 0;
    for (std::size_t i = 0; i < code.size();) {
        const auto length = 1 + ((code[i] >> 24) & 0xf);
        for (std::size_t p = 1; p < length; ++p)
            if (RegisterType(code[i + p]) == D3DSPR_TEMP) count = std::max<unsigned>(count, (code[i + p] & 0x7ff) + 1);
        i += length;
    }
    return count;
}

inline bool Append(std::vector<DWORD>& out, std::span<const std::uint32_t> code, const Mapping& map)
{
    for (std::size_t i = 0; i < code.size();) {
        const DWORD token = code[i];
        const auto length = 1 + ((token >> 24) & 0xf);
        out.push_back(token);
        for (std::size_t p = 1; p < length; ++p) {
            const DWORD operand = code[i + p];
            const DWORD bits = operand & 0x0fff0000, index = operand & 0x7ff;
            DWORD mapped = operand;
            switch (RegisterType(operand)) {
            case D3DSPR_TEMP: mapped = bits | Register(D3DSPR_TEMP, map.temps[index]); break;
            case D3DSPR_INPUT:
                if (index > 1) return false;
                mapped = bits | Register(D3DSPR_TEMP, index ? map.value : map.coordinates);
                break;
            case D3DSPR_COLOROUT:
                if (index) return false;
                mapped = bits | Register(D3DSPR_TEMP, map.value);
                break;
            case D3DSPR_CONST:
                if (index >= map.constants.size() || map.constants[index] < 0) return false;
                mapped = bits | Register(D3DSPR_CONST, DWORD(map.constants[index]));
                break;
            case D3DSPR_SAMPLER:
                if (index > 1) return false;
                mapped = bits | Register(D3DSPR_SAMPLER, map.samplers[index]);
                break;
            default: return false;
            }
            out.push_back(mapped);
        }
        i += length;
    }
    return true;
}

} // namespace splice

// The material patch: after each plain top-level texld of the diffuse map, FusionFix's bicubic filter and the detail
// grain; of the normal map, the detail slopes; of the specular map (with a normal map), specular AA. See the top.
inline Patched Link(std::span<const DWORD> source, int diffuse, int normal, int specular)
{
    constexpr DWORD Version = 0xffff0300, End = 0xffff;
    if (source.size() < 2 || source[0] != Version || diffuse < 0) return {};
    std::array<bool, 32> temps{};
    std::array<bool, 224> constants{};
    std::array<bool, 16> samplers{};
    enum class Kind { Diffuse, Normal, Specular };
    struct Site { std::size_t offset; Kind kind; };
    std::vector<Site> sites;
    std::size_t firstInstruction = 0, end = 0;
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
        if (!literal && !declaration && !firstInstruction) firstInstruction = offset;
        if (opcode == D3DSIO_IF || opcode == D3DSIO_IFC || opcode == D3DSIO_LOOP || opcode == D3DSIO_REP) ++depth;
        if (opcode == D3DSIO_ENDIF || opcode == D3DSIO_ENDLOOP || opcode == D3DSIO_ENDREP) --depth;
        for (std::size_t p = declaration ? 2 : 1; p < (literal ? 2 : length); ++p) {
            const DWORD operand = source[offset + p];
            if (!(operand & 0x80000000)) continue;
            const DWORD type = RegisterType(operand), reg = operand & 0x7ff;
            if (type == D3DSPR_TEMP && reg < temps.size()) temps[reg] = true;
            if (type == D3DSPR_CONST && reg < constants.size()) constants[reg] = true;
            if (type == D3DSPR_SAMPLER && reg < samplers.size()) samplers[reg] = true;
        }
        // A plain texld (no projection or bias) outside flow control, into a temporary that keeps its components
        if (opcode == D3DSIO_TEX && !(token & 0x00ff0000) && length == 4 && depth == 0) {
            const DWORD destination = source[offset + 1], coordinate = source[offset + 2], sampler = source[offset + 3];
            const int slot = RegisterType(sampler) == D3DSPR_SAMPLER ? int(sampler & 0x7ff) : -1;
            const DWORD mask = (destination >> 16) & 0xf;
            const bool plain = RegisterType(destination) == D3DSPR_TEMP && !(coordinate & 0x2000) && ((destination >> 20) & 0xf) == 0;
            if (plain && slot == diffuse && mask == 0xf) sites.push_back({offset, Kind::Diffuse});
            else if (plain && normal >= 0 && slot == normal && (mask & 0x3) == 0x3) sites.push_back({offset, Kind::Normal});
            else if (plain && normal >= 0 && specular >= 0 && slot == specular && (mask & 0x8)) sites.push_back({offset, Kind::Specular});
        }
        offset += length;
    }
    if (!end || end + 1 != source.size() || !firstInstruction ||
        std::none_of(sites.begin(), sites.end(), [](const Site& site) { return site.kind == Kind::Diffuse; })) return {};

    // A temporary is free at a site when the next instruction touching it, at the top level, overwrites all four
    // components without reading it (or nothing touches it again); the site's own result never is
    const auto deadAt = [&](DWORD candidate, std::size_t site) {
        if ((source[site + 1] & 0x7ff) == candidate) return false;
        int level = 0;
        for (std::size_t offset = site; offset < end;) {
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
    // Free temporaries at a site: below r30 first (contact shadows own r30-r31), r30-r31 only if the shader
    // already uses one of them (then contact shadows leave it alone anyway)
    const bool highTemps = temps[30] || temps[31];
    const auto freeAt = [&](std::size_t site, unsigned count, std::vector<DWORD>& chosen) {
        chosen.clear();
        for (DWORD r = 0; r < 32 && chosen.size() < count; ++r) {
            if (r >= 30 && !highTemps) break;
            if (!temps[r] || deadAt(r, site)) chosen.push_back(r);
        }
        return chosen.size() == count;
    };
    const unsigned bicubicTemps = splice::Temporaries(material_snippets::BicubicCode);
    const unsigned antialiasTemps = splice::Temporaries(material_snippets::SpecularAntialiasCode);

    // Constants: four set per draw, then the snippets' literals, all below c200 and unused by the shader
    std::vector<DWORD> freeConstants;
    for (DWORD c = 199; c > 0 && freeConstants.size() < 16; --c)
        if (!constants[c]) freeConstants.push_back(c);
    const std::size_t literalCount = std::size(material_snippets::BicubicLiterals) + std::size(material_snippets::SpecularAntialiasLiterals);
    if (freeConstants.size() < 4 + literalCount) return {};
    const DWORD tiles = freeConstants[0], bumps = freeConstants[1], size = freeConstants[2], antialias = freeConstants[3];
    // s14 and s15 are bound by the lamp visibility pass that follows this material patch.
    DWORD sampler = 13;
    while (sampler > 0 && samplers[sampler]) --sampler;
    if (samplers[sampler]) return {};

    Patched result;
    result.sampler = sampler;
    result.constants = {tiles, bumps, size, antialias};
    auto& out = result.tokens;
    out.assign(source.begin(), source.begin() + firstInstruction);
    out.insert(out.end(), {0x0200001f, 0x90000000, Register(D3DSPR_SAMPLER, sampler) | 0x000f0000});
    splice::Mapping bicubicMap, antialiasMap;
    bicubicMap.constants.fill(-1);
    antialiasMap.constants.fill(-1);
    std::size_t nextConstant = 4;
    const auto define = [&](const auto& literals, splice::Mapping& map) {
        for (const auto& literal : literals) {
            const DWORD host = freeConstants[nextConstant++];
            out.insert(out.end(), {0x05000051, Register(D3DSPR_CONST, host) | 0x000f0000, literal[1], literal[2], literal[3], literal[4]});
            map.constants[literal[0]] = int(host);
        }
    };
    define(material_snippets::BicubicLiterals, bicubicMap);
    define(material_snippets::SpecularAntialiasLiterals, antialiasMap);
    bicubicMap.constants[material_snippets::BicubicDiffuseSize] = int(size);
    antialiasMap.constants[material_snippets::SpecularAntialiasAntialias] = int(antialias);
    bicubicMap.samplers[0] = DWORD(diffuse);
    antialiasMap.samplers[1] = normal >= 0 ? DWORD(normal) : 0;

    constexpr DWORD Identity = 0xe4 << 16, X = 0x00 << 16, Y = 0x55 << 16, Z = 0xaa << 16;
    std::size_t next = 0;
    std::vector<DWORD> chosen;
    for (std::size_t offset = firstInstruction; offset < end;) {
        const auto length = shader_bytecode::TokenLength(source, offset);
        const Site* site = next < sites.size() && sites[next].offset == offset ? &sites[next] : nullptr;
        if (site) ++next;
        const unsigned needed = !site ? 0 : site->kind == Kind::Diffuse ? 2 + bicubicTemps :
            site->kind == Kind::Normal ? 1 : 1 + antialiasTemps;
        // No room for the bicubic filter (heavy ambient shaders): the grain alone; no room at all: the site stays
        // With a single free temporary the grain's coordinates are scaled before the texld, without a copy
        bool bicubic = site && site->kind == Kind::Diffuse, single = false;
        if (site && !freeAt(site->offset, needed, chosen)) {
            bicubic = false;
            if (site->kind != Kind::Diffuse || !freeAt(site->offset, 2, chosen)) {
                single = site->kind == Kind::Diffuse && freeAt(site->offset, 1, chosen);
                if (!single) site = nullptr;
            }
        }
        const DWORD target = source[offset + 1] & 0x7ff;
        if (site) {
            // The texture coordinates first: the texld may overwrite its own coordinate register
            if (single) out.insert(out.end(), {0x03000005, Register(D3DSPR_TEMP, chosen[0]) | (0x3 << 16), source[offset + 2],
                Register(D3DSPR_CONST, tiles) | X});
            else out.insert(out.end(), {0x02000001, Register(D3DSPR_TEMP, chosen[0]) | (0x3 << 16), source[offset + 2]});
        }
        out.insert(out.end(), source.begin() + offset, source.begin() + offset + length);
        if (site) {
            const DWORD coordinates = Register(D3DSPR_TEMP, chosen[0]);
            if (bicubic) {
                bicubicMap.temps = chosen.data() + 2;
                bicubicMap.coordinates = chosen[0];
                bicubicMap.value = target;
                if (!splice::Append(out, material_snippets::BicubicCode, bicubicMap)) return {};
                ++result.bicubicSites;
            }
            if (site->kind == Kind::Specular) {
                antialiasMap.temps = chosen.data() + 1;
                antialiasMap.coordinates = chosen[0];
                antialiasMap.value = target;
                if (!splice::Append(out, material_snippets::SpecularAntialiasCode, antialiasMap)) return {};
                ++result.specularSites;
            }
            if (site->kind != Kind::Specular) {
                const DWORD t = Register(D3DSPR_TEMP, site->kind == Kind::Diffuse && !single ? chosen[1] : chosen[0]);
                const DWORD source2 = site->kind == Kind::Diffuse ? coordinates : Register(D3DSPR_TEMP, chosen[0]);
                // Normal sites keep the coordinates in their only temporary until the fetch overwrites it; a single
                // temporary already holds the scaled coordinates
                if (!single) out.insert(out.end(), {0x03000005, t | (0x3 << 16), source2 | Identity, Register(D3DSPR_CONST, tiles) | X});
                out.insert(out.end(), {0x03000042, t | (0xf << 16), t | Identity, Register(D3DSPR_SAMPLER, sampler) | Identity});
                if (site->kind == Kind::Diffuse) {
                    out.insert(out.end(), {
                        0x04000004, t | (0x1 << 16), t | Z, Register(D3DSPR_CONST, tiles) | Y, Register(D3DSPR_CONST, tiles) | Z,
                        0x03000005, Register(D3DSPR_TEMP, target) | (0x7 << 16), Register(D3DSPR_TEMP, target) | Identity, t | X});
                    ++result.diffuseSites;
                } else {
                    out.insert(out.end(), {
                        0x04000004, t | (0x3 << 16), t | Identity, Register(D3DSPR_CONST, bumps) | X, Register(D3DSPR_CONST, bumps) | Y,
                        0x03000002, Register(D3DSPR_TEMP, target) | (0x3 << 16), Register(D3DSPR_TEMP, target) | Identity, t | Identity});
                    ++result.normalSites;
                }
            }
        }
        offset += length;
    }
    if (!result.diffuseSites) return {};
    out.push_back(End);
    return result;
}

class Shaders {
public:
    struct Entry {
        IDirect3DPixelShader9* shader = nullptr;
        DWORD sampler = 0;
        std::array<DWORD, 4> constants{};
    };

    void Reset()
    {
        for (const auto& [hash, entry] : patches_)
            if (entry.shader) IDirect3DPixelShader9_Release(entry.shader);
        patches_.clear();
        if (texture_) IDirect3DTexture9_Release(texture_);
        texture_ = nullptr;
        device_ = nullptr;
    }

    const Entry& Get(IDirect3DDevice9* device, IDirect3DPixelShader9* source, const shader_bytecode::Metadata& metadata)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        auto [entry, inserted] = patches_.try_emplace(metadata.hash);
        if (!inserted) return entry->second;
        UINT size = 0;
        if (FAILED(IDirect3DPixelShader9_GetFunction(source, nullptr, &size)) || !size || size > 65536 || size % sizeof(DWORD))
            return entry->second;
        std::vector<DWORD> original(size / sizeof(DWORD));
        if (FAILED(IDirect3DPixelShader9_GetFunction(source, original.data(), &size))) return entry->second;
        const auto patched = Link(original, metadata.diffuseSampler, metadata.normalSampler, metadata.specularSampler);
        if (patched.tokens.empty() ||
            FAILED(IDirect3DDevice9_CreatePixelShader(device, patched.tokens.data(), &entry->second.shader))) {
            entry->second = {};
            return entry->second;
        }
        entry->second.sampler = patched.sampler;
        entry->second.constants = patched.constants;
        return entry->second;
    }

    // Made once per device, in the managed pool so a device reset keeps it
    IDirect3DTexture9* Texture(IDirect3DDevice9* device)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        if (texture_ || failed_) return texture_;
        const auto levels = MakeLevels();
        if (FAILED(IDirect3DDevice9_CreateTexture(device, Size, Size, UINT(levels.size()), 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                &texture_, nullptr))) {
            texture_ = nullptr;
            failed_ = true;
            return nullptr;
        }
        for (UINT level = 0; level < levels.size(); ++level) {
            const int size = Size >> level;
            D3DLOCKED_RECT locked{};
            if (FAILED(IDirect3DTexture9_LockRect(texture_, level, &locked, nullptr, 0))) {
                IDirect3DTexture9_Release(texture_);
                texture_ = nullptr;
                failed_ = true;
                return nullptr;
            }
            for (int y = 0; y < size; ++y)
                std::memcpy(static_cast<std::uint8_t*>(locked.pBits) + y * locked.Pitch, &levels[level][y * size], size * 4);
            IDirect3DTexture9_UnlockRect(texture_, level);
        }
        return texture_;
    }

private:
    std::unordered_map<std::uint64_t, Entry> patches_;
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DTexture9* texture_ = nullptr;
    bool failed_ = false;
};

// How much a texture wants the grain, from one of its levels of about 256 texels: for a diffuse map the fine
// contrast of its light (each texel against its four neighbours, relative to the mean), for a normal map how far its
// normals lean on average. Concrete and plaster score high, paint, metal and tiles low.
struct Score {
    bool readable = false;
    float colour = 0.0f; // fine contrast of a diffuse map
    float bumps = 0.0f;  // mean lean of a normal map
    float gloss = 0.0f;  // mean alpha, a specular map's gloss
    float shine = 0.0f;  // mean light, a specular map's level
};

inline bool ReadLevel(IDirect3DTexture9* texture, UINT level, std::vector<float>& rgba, UINT& width, UINT& height)
{
    D3DSURFACE_DESC desc{};
    if (FAILED(IDirect3DTexture9_GetLevelDesc(texture, level, &desc)) || !desc.Width || !desc.Height) return false;
    const bool dxt1 = desc.Format == D3DFMT_DXT1;
    const bool dxt = dxt1 || desc.Format == D3DFMT_DXT2 || desc.Format == D3DFMT_DXT3 || desc.Format == D3DFMT_DXT4 ||
        desc.Format == D3DFMT_DXT5;
    const bool argb = desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8;
    if ((!dxt && !argb) || desc.Pool != D3DPOOL_MANAGED) return false;
    D3DLOCKED_RECT locked{};
    if (FAILED(IDirect3DTexture9_LockRect(texture, level, &locked, nullptr, D3DLOCK_READONLY)) || !locked.pBits) return false;
    width = desc.Width;
    height = desc.Height;
    rgba.assign(std::size_t(width) * height * 4, 1.0f);
    const auto put = [&](UINT x, UINT y, float r, float g, float b) {
        if (x >= width || y >= height) return;
        auto* t = &rgba[(std::size_t(y) * width + x) * 4];
        t[0] = r;
        t[1] = g;
        t[2] = b;
    };
    const auto alpha = [&](UINT x, UINT y, float a) {
        if (x < width && y < height) rgba[(std::size_t(y) * width + x) * 4 + 3] = a;
    };
    const auto* bits = static_cast<const std::uint8_t*>(locked.pBits);
    if (argb) {
        for (UINT y = 0; y < height; ++y)
            for (UINT x = 0; x < width; ++x) {
                const std::uint8_t* p = bits + y * locked.Pitch + x * 4;
                put(x, y, p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f);
                if (desc.Format == D3DFMT_A8R8G8B8) alpha(x, y, p[3] / 255.0f);
            }
    } else {
        // Only the colour block: DXT1 has it alone, DXT2-5 after an 8 byte alpha block (as FusionFix's ReadLevel)
        const UINT blockSize = dxt1 ? 8 : 16;
        for (UINT by = 0; by < (height + 3) / 4; ++by)
            for (UINT bx = 0; bx < (width + 3) / 4; ++bx) {
                const std::uint8_t* alphaBlock = bits + by * locked.Pitch + bx * blockSize;
                if (desc.Format == D3DFMT_DXT2 || desc.Format == D3DFMT_DXT3) {
                    for (UINT i = 0; i < 16; ++i) alpha(bx * 4 + (i & 3), by * 4 + (i >> 2), ((alphaBlock[i / 2] >> (4 * (i & 1))) & 15) / 15.0f);
                } else if (desc.Format == D3DFMT_DXT4 || desc.Format == D3DFMT_DXT5) {
                    float table[8];
                    table[0] = alphaBlock[0] / 255.0f;
                    table[1] = alphaBlock[1] / 255.0f;
                    for (int k = 2; k < 8; ++k) {
                        table[k] = alphaBlock[0] > alphaBlock[1] ? ((8 - k) * table[0] + (k - 1) * table[1]) / 7
                            : k < 6 ? ((6 - k) * table[0] + (k - 1) * table[1]) / 5 : k == 6 ? 0.0f : 1.0f;
                    }
                    std::uint64_t indices = 0;
                    for (int k = 0; k < 6; ++k) indices |= std::uint64_t(alphaBlock[2 + k]) << (8 * k);
                    for (UINT i = 0; i < 16; ++i) alpha(bx * 4 + (i & 3), by * 4 + (i >> 2), table[(indices >> (3 * i)) & 7]);
                }
                const std::uint8_t* block = bits + by * locked.Pitch + bx * blockSize + (dxt1 ? 0 : 8);
                const auto c0 = std::uint16_t(block[0] | (block[1] << 8)), c1 = std::uint16_t(block[2] | (block[3] << 8));
                float palette[4][3];
                const auto unpack = [](std::uint16_t c, float* out) {
                    out[0] = ((c >> 11) & 31) / 31.0f;
                    out[1] = ((c >> 5) & 63) / 63.0f;
                    out[2] = (c & 31) / 31.0f;
                };
                unpack(c0, palette[0]);
                unpack(c1, palette[1]);
                for (int c = 0; c < 3; ++c) {
                    if (!dxt1 || c0 > c1) {
                        palette[2][c] = (2 * palette[0][c] + palette[1][c]) / 3;
                        palette[3][c] = (palette[0][c] + 2 * palette[1][c]) / 3;
                    } else {
                        palette[2][c] = 0.5f * (palette[0][c] + palette[1][c]);
                        palette[3][c] = 0;
                    }
                }
                const std::uint32_t indices = block[4] | (block[5] << 8) | (block[6] << 16) | (std::uint32_t(block[7]) << 24);
                for (UINT i = 0; i < 16; ++i) {
                    const float* c = palette[(indices >> (2 * i)) & 3];
                    put(bx * 4 + (i & 3), by * 4 + (i >> 2), c[0], c[1], c[2]);
                }
            }
    }
    IDirect3DTexture9_UnlockRect(texture, level);
    return true;
}

inline Score Measure(IDirect3DBaseTexture9* base)
{
    Score score;
    if (!base || IDirect3DBaseTexture9_GetType(base) != D3DRTYPE_TEXTURE) return score;
    auto* texture = reinterpret_cast<IDirect3DTexture9*>(base);
    D3DSURFACE_DESC desc{};
    if (FAILED(IDirect3DTexture9_GetLevelDesc(texture, 0, &desc))) return score;
    UINT level = 0;
    const UINT levels = IDirect3DTexture9_GetLevelCount(texture);
    while (level + 1 < levels && std::max(desc.Width >> level, desc.Height >> level) > 256) ++level;
    std::vector<float> rgba;
    UINT width = 0, height = 0;
    if (!ReadLevel(texture, level, rgba, width, height) || width < 8 || height < 8) return score;
    const auto luma = [&](UINT x, UINT y) {
        const float* t = &rgba[(std::size_t(y % height) * width + x % width) * 4];
        return 0.2126f * t[0] + 0.7152f * t[1] + 0.0722f * t[2];
    };
    double mean = 0, contrast = 0, lean = 0, gloss = 0;
    for (UINT y = 0; y < height; ++y)
        for (UINT x = 0; x < width; ++x) {
            const float l = luma(x, y);
            mean += l;
            contrast += std::abs(l - 0.25f * (luma(x + 1, y) + luma(x + width - 1, y) + luma(x, y + 1) + luma(x, y + height - 1)));
            const float* t = &rgba[(std::size_t(y) * width + x) * 4];
            lean += std::sqrt((t[0] * 2 - 1) * (t[0] * 2 - 1) + (t[1] * 2 - 1) * (t[1] * 2 - 1));
            gloss += t[3];
        }
    const double texels = double(width) * height;
    score.readable = true;
    score.colour = float(contrast / texels / std::max(mean / texels, 0.05));
    score.bumps = float(lean / texels);
    score.gloss = float(gloss / texels);
    score.shine = float(mean / texels);
    return score;
}

inline float Smoothstep(float low, float high, float x)
{
    const float t = std::clamp((x - low) / (high - low), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

// Scores by texture, measured once each (a few a frame), forgotten now and then as the world streams textures
class Scores {
public:
    // The measured score; one not yet measured reads as unreadable until a frame has room for it
    const Score* Get(IDirect3DBaseTexture9* texture, bool& fresh)
    {
        fresh = false;
        if (!texture) return nullptr;
        D3DSURFACE_DESC desc{};
        if (IDirect3DBaseTexture9_GetType(texture) == D3DRTYPE_TEXTURE)
            IDirect3DTexture9_GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(texture), 0, &desc);
        const auto found = scores_.find(texture);
        if (found != scores_.end() && found->second.width == desc.Width && found->second.height == desc.Height &&
            found->second.format == desc.Format) return &found->second.score;
        if (measured_ >= PerFrame) return nullptr;
        ++measured_;
        fresh = true;
        auto& entry = scores_[texture];
        entry = {desc.Width, desc.Height, desc.Format, Measure(texture)};
        return &entry.score;
    }

    void NewFrame()
    {
        measured_ = 0;
        if (++frames_ % 3600 == 0) scores_.clear();
    }

    void Clear() { scores_.clear(); }

private:
    static constexpr unsigned PerFrame = 16;
    struct Entry {
        UINT width = 0, height = 0;
        D3DFORMAT format = D3DFMT_UNKNOWN;
        Score score;
    };
    std::unordered_map<IDirect3DBaseTexture9*, Entry> scores_;
    unsigned measured_ = 0, frames_ = 0;
};

} // namespace detail_texture
