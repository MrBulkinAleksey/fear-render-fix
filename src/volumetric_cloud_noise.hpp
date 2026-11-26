#pragma once

#include <d3d9.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace volumetric_clouds {

// From FusionFix postfxresources.ixx, CloudNoiseTex and CloudDetailTex. The texture upload uses
// the F.E.A.R. device directly. The noise generators and seeds are shared with the GTA IV effect.
inline HRESULT CreateCoverage(IDirect3DDevice9* device, IDirect3DTexture9** texture)
{
    constexpr int size = 1024;
    auto lattice = [](int x, int y, int seed) {
        std::uint32_t h = static_cast<std::uint32_t>(x) * 374761393u + static_cast<std::uint32_t>(y) * 668265263u + static_cast<std::uint32_t>(seed) * 2246822519u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return static_cast<float>((h ^ (h >> 16)) & 0xffff) / 65535.0f;
    };
    auto wrap = [](int i, int n) { return ((i % n) + n) % n; };
    // Value noise of the given octaves from cells0 cells a tile, each half the one before, 0 to 1.
    auto valueNoise = [&](int x, int y, int cells0, int octaves, int seed0) {
        float sum = 0.0f, total = 0.0f, amplitude = 1.0f;
        for (int octave = 0, cells = cells0; octave < octaves; ++octave, cells *= 2, amplitude *= 0.5f)
        {
            const float cell = static_cast<float>(size) / cells;
            const float fx = x / cell, fy = y / cell;
            const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
            float tx = fx - x0, ty = fy - y0;
            tx = tx * tx * (3.0f - 2.0f * tx);
            ty = ty * ty * (3.0f - 2.0f * ty);
            const int x1 = (x0 + 1) % cells, y1 = (y0 + 1) % cells;
            const int seed = seed0 + octave;
            const float a = lattice(x0, y0, seed), b = lattice(x1, y0, seed);
            const float c = lattice(x0, y1, seed), d = lattice(x1, y1, seed);
            const float ab = a + (b - a) * tx, cd = c + (d - c) * tx;
            sum += amplitude * (ab + (cd - ab) * ty);
            total += amplitude;
        }
        return sum / total;
    };
    // The highest heap over the cells around (x, y): 1 at a heap's middle, 0 at its radius. A heap
    // reaches up to 1.6 cells from its cell's corner (its middle within 0.15 to 0.85, its radius up
    // to 0.75), so the search takes two cells either way; one either way cut heaps off along the
    // cells' straight edges.
    auto heaps = [&](float x, float y, int cells, int seed) {
        const float cell = static_cast<float>(size) / cells;
        const float fx = x / cell, fy = y / cell;
        const int cx = static_cast<int>(std::floor(fx)), cy = static_cast<int>(std::floor(fy));
        float best = 0.0f;
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx)
            {
                const int nx = cx + dx, ny = cy + dy;
                const int wx = wrap(nx, cells), wy = wrap(ny, cells);
                const float px = nx + 0.15f + 0.7f * lattice(wx, wy, seed), py = ny + 0.15f + 0.7f * lattice(wy, wx, seed + 1);
                const float radius = 0.35f + 0.4f * lattice(wx, wy, seed + 2);
                const float distance = std::sqrt((px - fx) * (px - fx) + (py - fy) * (py - fy));
                best = std::max(best, std::clamp(1.0f - distance / radius, 0.0f, 1.0f));
            }
        return best;
    };

    constexpr int heapCells = 6;
    const float warpReach = static_cast<float>(size) / heapCells * 0.6f;
    std::vector<float> value(size * size, 0.0f);
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x)
        {
            const float wx = x + (valueNoise(x, y, 16, 3, 300) - 0.5f) * warpReach;
            const float wy = y + (valueNoise(x, y, 16, 3, 310) - 0.5f) * warpReach;
            value[y * size + x] = heaps(wx, wy, heapCells, 50) + 0.35f * heaps(wx, wy, heapCells * 2, 60) + 0.3f * valueNoise(x, y, 64, 4, 400);
        }
    {
        std::vector<int> order(value.size());
        for (std::size_t i = 0; i < order.size(); ++i)
            order[i] = static_cast<int>(i);
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return value[a] < value[b]; });
        const float last = static_cast<float>(order.size() - 1);
        for (std::size_t rank = 0; rank < order.size(); ++rank)
            value[order[rank]] = rank / last;
    }

    IDirect3DTexture9* coverage = nullptr;
    const bool wide = SUCCEEDED(IDirect3DDevice9_CreateTexture(device, size, size, 0, 0,
        D3DFMT_L16, D3DPOOL_MANAGED, &coverage, nullptr));
    if (!wide) {
        const HRESULT result = IDirect3DDevice9_CreateTexture(device, size, size, 0, 0,
            D3DFMT_L8, D3DPOOL_MANAGED, &coverage, nullptr);
        if (FAILED(result)) return result;
    }

    HRESULT result = S_OK;
    for (DWORD level = 0, n = size; level < IDirect3DTexture9_GetLevelCount(coverage); ++level, n /= 2) {
        D3DLOCKED_RECT locked{};
        result = IDirect3DTexture9_LockRect(coverage, level, &locked, nullptr, 0);
        if (FAILED(result)) break;
        for (DWORD y = 0; y < n; ++y) {
            auto* row = static_cast<std::uint8_t*>(locked.pBits) + y * locked.Pitch;
            for (DWORD x = 0; x < n; ++x) {
                const float v = std::clamp(value[y * n + x], 0.0f, 1.0f);
                if (wide) reinterpret_cast<std::uint16_t*>(row)[x] = static_cast<std::uint16_t>(v * 65535.0f + 0.5f);
                else row[x] = static_cast<std::uint8_t>(v * 255.0f + 0.5f);
            }
        }
        result = IDirect3DTexture9_UnlockRect(coverage, level);
        if (FAILED(result)) break;

        const DWORD half = n / 2;
        for (DWORD y = 0; y < half; ++y)
            for (DWORD x = 0; x < half; ++x)
                value[y * half + x] = 0.25f * (value[2 * y * n + 2 * x] + value[2 * y * n + 2 * x + 1] +
                    value[(2 * y + 1) * n + 2 * x] + value[(2 * y + 1) * n + 2 * x + 1]);
    }
    if (FAILED(result)) IDirect3DTexture9_Release(coverage);
    else *texture = coverage;
    return result;
}

inline HRESULT CreateDetail(IDirect3DDevice9* device, IDirect3DVolumeTexture9** texture)
{
    constexpr int size = 64;
    auto hash = [](int x, int y, int z, int seed) {
        std::uint32_t h = static_cast<std::uint32_t>(x) * 73856093u ^ static_cast<std::uint32_t>(y) * 19349663u ^ static_cast<std::uint32_t>(z) * 83492791u ^
                     static_cast<std::uint32_t>(seed) * 2654435761u;
        h = (h ^ (h >> 15)) * 2246822519u;
        h = (h ^ (h >> 13)) * 3266489917u;
        return h ^ (h >> 16);
    };
    // Two channels of the same Worley noise from different points: the outline's wander reads both
    // at once where it took two reads of one, and the fine billows swirl by both.
    std::vector<float> value[2] = { std::vector<float>(size * size * size, 0.0f), std::vector<float>(size * size * size, 0.0f) };
    const int seeds[2] = { 17, 29 };
    const int cellCounts[3] = { 4, 8, 16 };
    const float weights[3] = { 0.625f, 0.25f, 0.125f };
    for (int channel = 0; channel < 2; ++channel)
    {
        for (int octave = 0; octave < 3; ++octave)
        {
            const int cells = cellCounts[octave];
            const float cell = static_cast<float>(size) / cells;
            // One feature point per cell, at a random place inside it.
            std::vector<float> points(cells * cells * cells * 3);
            for (int i = 0; i < cells * cells * cells; ++i)
                for (int k = 0; k < 3; ++k)
                    points[i * 3 + k] = static_cast<float>(hash(i, k, octave, seeds[channel]) & 0xffff) / 65535.0f;
            for (int z = 0; z < size; ++z)
                for (int y = 0; y < size; ++y)
                    for (int x = 0; x < size; ++x)
                    {
                        const float fx = (x + 0.5f) / cell, fy = (y + 0.5f) / cell, fz = (z + 0.5f) / cell;
                        const int cx = static_cast<int>(fx), cy = static_cast<int>(fy), cz = static_cast<int>(fz);
                        float nearest = 3.0f;
                        for (int dz = -1; dz <= 1; ++dz)
                            for (int dy = -1; dy <= 1; ++dy)
                                for (int dx = -1; dx <= 1; ++dx)
                                {
                                    const int nx = cx + dx, ny = cy + dy, nz = cz + dz;
                                    const int wx = (nx + cells) % cells, wy = (ny + cells) % cells, wz = (nz + cells) % cells;
                                    const float* pt = &points[((wz * cells + wy) * cells + wx) * 3];
                                    const float ex = nx + pt[0] - fx, ey = ny + pt[1] - fy, ez = nz + pt[2] - fz;
                                    nearest = std::min(nearest, ex * ex + ey * ey + ez * ez);
                                }
                        value[channel][(z * size + y) * size + x] += weights[octave] * (1.0f - std::clamp(std::sqrt(nearest), 0.0f, 1.0f));
                    }
        }
        const auto [lo, hi] = std::minmax_element(value[channel].begin(), value[channel].end());
        const float minValue = *lo, range = std::max(*hi - *lo, 1e-5f);
        for (auto& v : value[channel])
            v = (v - minValue) / range;
    }

    IDirect3DVolumeTexture9* detail = nullptr;
    const bool wide = SUCCEEDED(IDirect3DDevice9_CreateVolumeTexture(device, size, size, size, 1, 0,
        D3DFMT_G16R16, D3DPOOL_MANAGED, &detail, nullptr));
    if (!wide) {
        const HRESULT result = IDirect3DDevice9_CreateVolumeTexture(device, size, size, size, 1, 0,
            D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &detail, nullptr);
        if (FAILED(result)) return result;
    }
    D3DLOCKED_BOX box{};
    HRESULT result = IDirect3DVolumeTexture9_LockBox(detail, 0, &box, nullptr, 0);
    if (SUCCEEDED(result)) {
        for (int z = 0; z < size; ++z)
            for (int y = 0; y < size; ++y) {
                auto* row = reinterpret_cast<DWORD*>(static_cast<char*>(box.pBits) + z * box.SlicePitch + y * box.RowPitch);
                for (int x = 0; x < size; ++x) {
                    const std::size_t index = (z * size + y) * size + x;
                    const float r = value[0][index], g = value[1][index];
                    if (wide) row[x] = DWORD(r * 65535.0f + 0.5f) | (DWORD(g * 65535.0f + 0.5f) << 16);
                    else row[x] = D3DCOLOR_ARGB(255, DWORD(r * 255.0f + 0.5f), DWORD(g * 255.0f + 0.5f), 0);
                }
            }
        result = IDirect3DVolumeTexture9_UnlockBox(detail, 0);
    }
    if (FAILED(result)) IDirect3DVolumeTexture9_Release(detail);
    else *texture = detail;
    return result;
}

} // namespace volumetric_clouds
