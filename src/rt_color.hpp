#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rt_color {

// RGB bytes are retained as stored so filtering can decode sRGB before mixing neighboring texels.
constexpr std::uint32_t Rgba(unsigned r, unsigned g, unsigned b)
{
    return r | (g << 8) | (b << 16) | 0xff000000u;
}

constexpr unsigned Expand5(unsigned value) { return (value << 3) | (value >> 2); }
constexpr unsigned Expand6(unsigned value) { return (value << 2) | (value >> 4); }

constexpr std::uint32_t From565(unsigned value)
{
    return Rgba(Expand5(value >> 11), Expand6((value >> 5) & 63), Expand5(value & 31));
}

constexpr std::uint32_t Interpolate(std::uint32_t a, std::uint32_t b, unsigned weightA, unsigned weightB)
{
    std::uint32_t result = 0xff000000u;
    for (unsigned shift = 0; shift < 24; shift += 8)
        result |= ((((a >> shift) & 255) * weightA + ((b >> shift) & 255) * weightB) / (weightA + weightB)) << shift;
    return result;
}

inline bool Decode(std::uint32_t format, const std::uint8_t* input, std::size_t pitch,
    unsigned width, unsigned height, std::uint32_t* output)
{
    if (!input || !output || !width || !height) return false;
    constexpr std::uint32_t Dxt1 = 0x31545844, Dxt3 = 0x33545844, Dxt5 = 0x35545844;
    if (format == Dxt1 || format == Dxt3 || format == Dxt5) {
        const unsigned blockBytes = format == Dxt1 ? 8 : 16;
        if (pitch < ((width + 3) / 4) * blockBytes) return false;
        for (unsigned by = 0; by < height; by += 4) {
            for (unsigned bx = 0; bx < width; bx += 4) {
                const auto* color = input + (by / 4) * pitch + (bx / 4) * blockBytes + (blockBytes - 8);
                std::uint16_t first, second;
                std::uint32_t indices;
                std::memcpy(&first, color, 2);
                std::memcpy(&second, color + 2, 2);
                std::memcpy(&indices, color + 4, 4);
                const auto a = From565(first), b = From565(second);
                const bool transparent = format == Dxt1 && first <= second;
                const std::uint32_t palette[] = {a, b, transparent ? Interpolate(a, b, 1, 1) : Interpolate(a, b, 2, 1),
                    transparent ? 0u : Interpolate(a, b, 1, 2)};
                for (unsigned y = 0; y < 4 && by + y < height; ++y)
                    for (unsigned x = 0; x < 4 && bx + x < width; ++x)
                        output[(by + y) * width + bx + x] = palette[(indices >> (2 * (y * 4 + x))) & 3];
            }
        }
        return true;
    }

    // D3DFMT_R8G8B8 uses BGR bytes. A8B8G8R8 / X8B8G8R8 use the opposite channel order.
    const unsigned stride = format == 20 ? 3 : format == 21 || format == 22 || format == 32 || format == 33 ? 4 :
        format >= 23 && format <= 26 ? 2 : 0;
    if (!stride || pitch < width * stride) return false;
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const auto* texel = input + y * pitch + x * stride;
            auto& dst = output[y * width + x];
            if (stride >= 3) {
                dst = format == 32 || format == 33 ? Rgba(texel[0], texel[1], texel[2]) : Rgba(texel[2], texel[1], texel[0]);
            } else {
                std::uint16_t value;
                std::memcpy(&value, texel, 2);
                constexpr unsigned Mask5 = 31, Mask4 = 15;
                if (format == 23) dst = From565(value);
                else if (format == 26) dst = Rgba(17 * ((value >> 8) & Mask4), 17 * ((value >> 4) & Mask4), 17 * (value & Mask4));
                else dst = Rgba(Expand5((value >> 10) & Mask5), Expand5((value >> 5) & Mask5), Expand5(value & Mask5));
            }
        }
    }
    return true;
}

} // namespace rt_color
