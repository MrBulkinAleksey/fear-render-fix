#pragma once

// Sikkmod v3 seeds its GTAO slices, SSR ray start and soft-shadow blur with interleaved gradient noise of the pixel:
//   frac(52.98 * frac(dot(pixel, (0.06711056, 0.00583715)) + 0))
// compiled as one dp2add whose added term is a literal zero. The noise is the same every frame, so FSR, which
// accumulates frames, keeps it as a fixed pattern. With FSR on, this copy takes the added term from a constant the
// plugin moves along a golden-ratio sequence every frame: the pattern changes each frame and FSR averages it out.

#include <d3d9.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <vector>

#include "shader_bytecode.hpp"

namespace temporal_noise {

constexpr float GradientX = 0.0671105608f, GradientY = 0.00583714992f;

constexpr DWORD RegisterType(DWORD token)
{
    return ((token >> 28) & 7) | ((token >> 8) & 0x18);
}

struct Patched {
    std::vector<DWORD> tokens;
    DWORD constant = 0; // its .x is added to the noise's dot product
    unsigned sites = 0;
};

inline Patched Link(std::span<const DWORD> source)
{
    if (source.size() < 2 || source[0] != 0xffff0300) return {};
    // Literal constants of the shader, and every float constant it names
    std::unordered_map<DWORD, std::array<float, 4>> literals;
    std::vector<bool> used(224);
    std::vector<std::size_t> candidates;
    std::size_t end = 0;
    for (std::size_t offset = 1; offset < source.size();) {
        const DWORD token = source[offset];
        if (token == 0xffff) {
            end = offset;
            break;
        }
        const auto length = shader_bytecode::TokenLength(source, offset);
        if (!length) return {};
        const DWORD opcode = token & 0xffff;
        if (opcode != 0xfffe) {
            if (opcode == D3DSIO_DEF) {
                std::array<float, 4> values;
                std::memcpy(values.data(), &source[offset + 2], sizeof(values));
                literals[source[offset + 1] & 0x7ff] = values;
            }
            if (opcode == D3DSIO_DP2ADD && length == 5) candidates.push_back(offset);
            const std::size_t last = opcode == D3DSIO_DEF ? 2 : length;
            for (std::size_t p = opcode == D3DSIO_DCL ? 2 : 1; p < last; ++p) {
                const DWORD operand = source[offset + p];
                if ((operand & 0x80000000) && RegisterType(operand) == D3DSPR_CONST && (operand & 0x7ff) < used.size())
                    used[operand & 0x7ff] = true;
            }
        }
        offset += length;
    }
    if (!end || end + 1 != source.size()) return {};
    DWORD constant = 223;
    while (constant > 0 && used[constant]) --constant;
    if (!constant) return {};

    // The component a source reads for the given lane of its swizzle
    const auto component = [](DWORD operand, unsigned lane) { return (operand >> (16 + 2 * lane)) & 3; };
    const auto plain = [](DWORD operand) {
        return (operand & 0x80000000) && RegisterType(operand) == D3DSPR_CONST && !(operand & 0x2000) &&
            ((operand >> 24) & 0xf) == 0;
    };
    Patched result;
    result.tokens.assign(source.begin(), source.end());
    for (const auto offset : candidates) {
        const DWORD gradient = source[offset + 3], added = source[offset + 4];
        if (!plain(gradient) || !plain(added)) continue;
        const auto g = literals.find(gradient & 0x7ff), a = literals.find(added & 0x7ff);
        if (g == literals.end() || a == literals.end()) continue;
        const auto equal = [](float value, float expected) { return std::fabs(value - expected) <= 1e-8f; };
        if (!equal(g->second[component(gradient, 0)], GradientX) || !equal(g->second[component(gradient, 1)], GradientY) ||
            a->second[component(added, 0)] != 0.0f) continue;
        result.tokens[offset + 4] = 0x80000000 | (D3DSPR_CONST << 28) | constant; // cN.xxxx
        ++result.sites;
    }
    if (!result.sites) return {};
    result.constant = constant;
    return result;
}

// Golden-ratio steps: every pixel's noise visits the unit interval evenly over consecutive frames
inline float Offset(unsigned frame)
{
    const double value = double(frame % 4096) * 0.6180339887498949;
    return float(value - std::floor(value));
}

class Shaders {
public:
    struct Entry {
        IDirect3DPixelShader9* shader = nullptr;
        DWORD constant = 0;
    };

    void Reset()
    {
        for (const auto& [hash, entry] : patches_)
            if (entry.shader) IDirect3DPixelShader9_Release(entry.shader);
        patches_.clear();
        device_ = nullptr;
    }

    const Entry& Get(IDirect3DDevice9* device, IDirect3DPixelShader9* source, std::uint64_t hash)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        auto [entry, inserted] = patches_.try_emplace(hash);
        if (!inserted) return entry->second;
        UINT size = 0;
        if (FAILED(IDirect3DPixelShader9_GetFunction(source, nullptr, &size)) || !size || size > 65536 || size % sizeof(DWORD))
            return entry->second;
        std::vector<DWORD> original(size / sizeof(DWORD));
        if (FAILED(IDirect3DPixelShader9_GetFunction(source, original.data(), &size))) return entry->second;
        const auto patched = Link(original);
        if (patched.tokens.empty() ||
            FAILED(IDirect3DDevice9_CreatePixelShader(device, patched.tokens.data(), &entry->second.shader))) {
            entry->second = {};
            return entry->second;
        }
        entry->second.constant = patched.constant;
        return entry->second;
    }

private:
    std::unordered_map<std::uint64_t, Entry> patches_;
    IDirect3DDevice9* device_ = nullptr;
};

} // namespace temporal_noise
