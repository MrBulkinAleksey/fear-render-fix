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
constexpr std::uint32_t Version = 21;

// Shared::configureFlags: set by the game before Configure, GameFence cleared by the helper if it falls back to CPU sync
constexpr std::uint32_t ConfigureWine = 1u << 0;      // Wine/Proton: shared textures without UAV, opaque Win32 handles
constexpr std::uint32_t ConfigureGameFence = 1u << 1; // Wine/Proton: fence handles are the game's exported timeline semaphores

enum class Command : std::uint32_t { None, Configure, Evaluate, Shutdown, TraceDiffuse };
enum class Status : std::uint32_t { Pending, Ok, Failed };

// Color through Output carry the bytes of D3D9's A8R8G8B8/X8R8G8B8 in R8G8B8A8_UNORM. ObjectMotion holds
// object_motion.hlsl's encoding. NativeColor is the scene before our lighting and effects. Lighting outputs are
// R16G16B16A16_FLOAT. Occlusion and Bounce are half resolution, Reflection the render size, all
// with view depth in alpha. LampShadows holds four radial depth maps in a fixed-size cube atlas.
enum Texture : unsigned {
    Color, PackedDepth, ObjectMotion, ReflectionNormals, ReflectionSpecular, NativeColor, ReflectionSource, AmbientColor,
    Output, Generated, Occlusion, Bounce, Reflection, LampShadows, TextureCount
};
constexpr unsigned LightingTextures = TextureCount - Occlusion;

// Shared::rtView: the debug view in its low three bits (0-4), and what the helper traces for the game
constexpr std::uint32_t RtViewMask = 7;
constexpr std::uint32_t RtOcclusionForGame = 8;
constexpr std::uint32_t RtBounceForGame = 16;
constexpr std::uint32_t RtReflectionForGame = 32;
constexpr std::uint32_t RtLampShadowsForGame = 64;
constexpr std::uint32_t RtLampLight = 128;
constexpr std::uint32_t RtReflectionNormals = 256;
constexpr std::uint32_t RtReflectionNormalsSrgb = 512;
constexpr std::uint32_t RtNativeColor = 1024;
constexpr std::uint32_t RtReflectionSource = 2048; // SSR input after scene lighting, before reflections and effects
constexpr std::uint32_t RtDiffuseViewReady = 4096; // Show the diffuse pass already queued for this frame
constexpr std::uint32_t RtAmbientColor = 8192; // opaque scene before the game's additive light passes
constexpr std::uint32_t RtFastReflections = 16384; // [RayTracing] FastReflections: smooth texels in a checkerboard
// Live rt-skip: parts of the trace left out to measure their cost (rt_trace.hlsl Skip*), 9 bits from bit 15
constexpr std::uint32_t RtSkipShift = 15, RtSkipMask = 511;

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
    std::uint32_t diffuseReady; // TraceDiffuse answer: the current view was traced and queued for the game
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
    float reflectionFullRoughness; // Evaluate: a receiver smoother than this traces its own reflection ray (the game's
                                   // [Lighting] ScreenReflectionsFullRes), a rougher one at every second pixel both ways
    float reflectionReactive;      // Evaluate: FSR's reactive mask on reflective surfaces at most ([Lighting]
                                   // ReflectionReactive, 0 off)
    float bounceEmissive;          // Evaluate: the traced bounce's light from glowing surfaces, times this ([RayTracing]
                                   // BounceEmissive)
    float ambientScale;            // Evaluate: the rebuilt ambient at traced hits, times this ([RayTracing] AmbientScale)
    std::uint32_t quality, effects, budgetMs;
    float sky[4];
    std::uint32_t generated;
    std::uint32_t configureFlags;  // Configure: ConfigureWine, ConfigureGameFence
};

// The same layout in the 32-bit plugin and the 64-bit helper
static_assert(offsetof(Shared, fenceValue) == 56 && offsetof(Shared, camera) == 64);
static_assert(offsetof(Shared, responseSerial) == 180 && offsetof(Shared, textureHandles) == 192);
static_assert(offsetof(Shared, message) == 320 && offsetof(Shared, jitterX) == 576 && offsetof(Shared, objectMotion) == 584 &&
    offsetof(Shared, reflectionFullRoughness) == 592 && offsetof(Shared, reflectionReactive) == 596 && offsetof(Shared, bounceEmissive) == 600 &&
    offsetof(Shared, ambientScale) == 604 && offsetof(Shared, sky) == 620 && sizeof(Shared) == 648);

} // namespace fsr_link
