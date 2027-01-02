#pragma once

#include "rt_scene.hpp"

namespace rt_scene {

// dxrskin consumes one UNORM8x4 word and one byte-index word per vertex.
// Only normalize round-off in a unit sum. SkinPoint uses the original sum,
// so malformed and non-normalized inputs must stay on the CPU path.
inline bool PackInfluences(const SkinnedMesh& mesh, std::uint32_t count,
                           std::vector<std::uint32_t>& words)
{
    words.clear();
    if (!mesh.valid || !count || count > 192 || mesh.bind.empty() || mesh.bind.size() % 3 ||
        mesh.weights.size() != mesh.bind.size() || mesh.bones.size() != mesh.bind.size()) return false;
    words.reserve(2 * (mesh.bind.size() / 3));
    for (std::size_t i = 0; i < mesh.bind.size(); i += 3) {
        float total = 0;
        std::uint32_t ids = 0, weights = 0;
        for (unsigned j = 0; j < 3; ++j) {
            const float weight = mesh.weights[i+j];
            if (!(weight >= 0 && weight <= 1)) return false;
            if (weight == 0) continue;
            if (mesh.bones[i+j] >= count) return false;
            total += weight;
            ids |= std::uint32_t(mesh.bones[i+j]) << (8*j);
            weights |= std::uint32_t(weight*255.f + 0.5f) << (8*j);
        }
        if (std::abs(total-1.f) > 0.0001f) return false;
        words.push_back(weights);
        words.push_back(ids);
    }
    return true;
}

inline bool PackPalette(const float (*rows)[4], std::uint32_t registers, std::vector<float>& palette)
{
    if (!rows || registers < 3 || registers/3 > 192) return false;
    palette.resize(registers/3 * 12);
    for (unsigned i = 0; i < registers/3; ++i)
        for (unsigned col = 0; col < 4; ++col)
            for (unsigned row = 0; row < 3; ++row) {
                const float f = rows[3*i+row][col];
                if (!std::isfinite(f)) return false;
                palette[12*i+3*col+row] = f;
            }
    return true;
}

} // namespace rt_scene
