#pragma once

// Shared memory between the 32-bit plugin and the 64-bit FEAR.FsrReplay.exe --serve helper, which runs FSR every frame.
//
// The helper creates shared D3D12 textures and two shared fences and duplicates their handles into the game. The plugin
// imports them into DXVK's Vulkan device. Each frame it copies the scene and the packed depth into the shared textures
// on DXVK's queue and signals the input fence, posts Evaluate, then queues a copy of the shared output back into the
// back buffer behind a wait for the output fence. The helper waits for the input fence on its own queue, decodes depth,
// derives camera motion, runs FSR and signals the output fence. The CPU of neither side waits for the GPU.

#include <cstddef>
#include <cstdint>

#include "fsr_live_input.hpp"

namespace fsr_link {

constexpr std::uint32_t Magic = 0x314b4c46; // FLK1, little endian
constexpr std::uint32_t Version = 7;

enum class Command : std::uint32_t { None, Configure, Evaluate, Shutdown };
enum class Status : std::uint32_t { Pending, Ok, Failed };

// Shared textures. All but Occlusion are R8G8B8A8_UNORM holding the bytes of D3D9's A8R8G8B8/X8R8G8B8, so B is in the
// red channel: Vulkan copies between the two 32-bit formats byte for byte. ObjectMotion holds object_motion.hlsl's
// encoding. Occlusion and Bounce are R16G16B16A16_FLOAT at half the render size ((width + 1) / 2): the ray-traced
// ambient occlusion in .r, the bounced light in .rgb, the view depth in .a, as the game's own occlusion and bounce
// histories hold them (D3D9 A16B16G16R16F).
enum Texture : unsigned { Color, PackedDepth, ObjectMotion, Output, Occlusion, Bounce, TextureCount };

// Shared::rtView: the debug view in its low three bits (0-4), and what the helper traces for the game
constexpr std::uint32_t RtViewMask = 7;
constexpr std::uint32_t RtOcclusionForGame = 8;
constexpr std::uint32_t RtBounceForGame = 16;

struct Shared {
    // Written once by the game before the helper starts
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t gameProcessId;
    std::uint32_t adapterLuidLow;
    std::int32_t adapterLuidHigh;

    // Request: the game fills it, increments requestSerial and sets the request event
    std::uint32_t requestSerial;
    Command command;
    std::uint32_t width;          // Configure: render size of Color and PackedDepth
    std::uint32_t height;
    std::uint32_t outputWidth;    // Configure: size of Output
    std::uint32_t outputHeight;
    std::uint32_t reset;          // Evaluate: drop FSR's history
    float frameTimeMs;            // Evaluate
    float sharpness;              // Evaluate: 0 = RCAS off
    std::uint64_t fenceValue;     // Evaluate: the game signals the input fence and waits for the output fence at it
    fsr_live::CameraConstants camera; // Evaluate: this frame's scene transforms and depth packing

    // Answer: the helper fills it, sets responseSerial = requestSerial and sets the response event
    std::uint32_t responseSerial;
    Status status;
    std::uint32_t padding;
    std::uint64_t textureHandles[TextureCount]; // Configure: duplicated into the game, which closes them
    std::uint64_t inputFenceHandle;
    std::uint64_t outputFenceHandle;
    char message[256];

    // Evaluate: how far the game shifted this frame's scene, in render pixels, x right and y down
    float jitterX;
    float jitterY;
    std::uint32_t objectMotion;   // Evaluate: ObjectMotion holds this frame's moving objects
    std::uint32_t rtView;         // Evaluate: 1 the ray-traced occlusion over the left half of the output, 2 over all of it,
                                  // 3 the alignment check, 4 the bounce; RtOcclusionForGame, RtBounceForGame: into the
                                  // shared Occlusion, Bounce as well
};

// The same layout in the 32-bit plugin and the 64-bit helper
static_assert(offsetof(Shared, fenceValue) == 56 && offsetof(Shared, camera) == 64);
static_assert(offsetof(Shared, responseSerial) == 180 && offsetof(Shared, textureHandles) == 192);
static_assert(offsetof(Shared, message) == 256 && offsetof(Shared, jitterX) == 512 && offsetof(Shared, objectMotion) == 520 &&
    sizeof(Shared) == 528);

} // namespace fsr_link
