#pragma once

#include <cstddef>
#include <cstdint>

namespace fsr_live {

constexpr std::uint32_t Magic = 0x31525346; // FSR1, little endian
constexpr unsigned FrameCount = 2;
constexpr std::uint32_t MaxOutputExtent = 4096;

struct CameraConstants {
    float objectToClip[4][4];
    float objectToWorld[3][4];
    float clipDepthScale;
};

// Two frames, each with tightly packed BGRA scene pixels followed by RGB-encoded depth in BGRA pixels.
struct Input {
    std::uint32_t magic;
    std::uint32_t width;
    std::uint32_t height;
    float frameTime;
    CameraConstants camera[FrameCount];
};
static_assert(sizeof(CameraConstants) == 116 && sizeof(Input) == 248);

constexpr bool ValidSize(std::uint32_t width, std::uint32_t height)
{
    constexpr auto maxInputExtent = MaxOutputExtent * 2 / 3;
    return width > 0 && height > 0 && width <= maxInputExtent && height <= maxInputExtent;
}

constexpr std::uint32_t QualityExtent(std::uint32_t input)
{
    return (input * 3 + 1) / 2;
}

constexpr std::size_t ImageBytes(const Input& input)
{
    return std::size_t(input.width) * input.height * 4;
}

constexpr std::size_t MappingBytes(const Input& input)
{
    return sizeof(Input) + ImageBytes(input) * 2 * FrameCount;
}

constexpr std::size_t FrameOffset(const Input& input, unsigned frame)
{
    return ImageBytes(input) * 2 * frame;
}

} // namespace fsr_live
