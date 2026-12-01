#pragma once

// The ray-traced scene from the 32-bit plugin to the 64-bit helper: a second shared mapping, beside fsr_link's
// request block, handed to the helper as a fifth handle when [RayTracing] is on.
//
// The game writes it just before it posts Evaluate, after it has collected the answer to the one before, and the helper
// reads it while it handles that Evaluate: neither side touches it while the other may. Each payload holds the
// geometries the helper has not had yet (positions and triangles, compacted to the vertices the triangles use) and the
// whole instance list of the frame. An epoch change drops everything the helper holds (a level was unloaded).

#include <cstddef>
#include <cstdint>

namespace rt_link {

constexpr std::uint32_t Magic = 0x31545246; // FRT1, little endian
constexpr std::uint32_t Version = 3;

constexpr std::size_t HeaderBytes = 4096;
constexpr std::size_t MaxInstances = 16384;
constexpr std::size_t GeometryBytes = 16u << 20;
constexpr unsigned MaxLights = 12;
constexpr unsigned ShadowLights = 4;
constexpr unsigned ShadowFaceSize = 128;
constexpr unsigned ShadowWidth = 3 * ShadowFaceSize;
constexpr unsigned ShadowHeight = 2 * ShadowFaceSize;
constexpr std::uint32_t ProjectedLight = 1;

struct Light {
    float position[3];
    float inverseRadius;
    float color[3];             // linear, before the light's distance attenuation
    std::uint32_t flags;
};
static_assert(sizeof(Light) == 32);

struct InstanceRecord {
    std::uint64_t geometry;     // GeometryRecord::key, sent in this payload or one before in the same epoch
    std::uint32_t flags;
    std::uint32_t padding;
    float objectToWorld[3][4];  // rows, as D3D12_RAYTRACING_INSTANCE_DESC::Transform
};
static_assert(sizeof(InstanceRecord) == 64);

// Followed by vertexCount float3 positions (object space), then triangleCount * 3 uint32 indices into them; the next
// record starts at the next multiple of 16 bytes. DynamicGeometry in triangleCount: a skinned character's pose of this
// payload, rebuilt every time it comes; one that stops coming is dropped. AlphaGeometry in vertexCount: alpha tested,
// the indices followed by six floats a triangle (its corners' texture coordinates), an AlphaRecord, then one
// byte of alpha per texel in row order, padded to the next uint32 boundary.
struct GeometryRecord {
    std::uint64_t key;
    std::uint32_t vertexCount;
    std::uint32_t triangleCount;
};
static_assert(sizeof(GeometryRecord) == 16);

struct AlphaRecord {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t reference;
};
static_assert(sizeof(AlphaRecord) == 12);

constexpr std::uint32_t DynamicGeometry = 0x80000000u;
constexpr std::uint32_t AlphaGeometry = 0x80000000u;
constexpr std::uint32_t MaxAlphaSide = 256;

constexpr std::size_t AlphaWords(std::uint32_t width, std::uint32_t height)
{
    return (std::size_t(width) * height + 3) / 4;
}

// A record's size; for an alpha tested one, give its alpha image's size too
constexpr std::size_t RecordBytes(std::uint32_t vertexCount, std::uint32_t triangleCount, std::uint32_t alphaWidth = 0,
    std::uint32_t alphaHeight = 0)
{
    const bool alpha = (vertexCount & AlphaGeometry) != 0;
    vertexCount &= ~AlphaGeometry;
    triangleCount &= ~DynamicGeometry;
    const std::size_t extra = alpha
        ? std::size_t(triangleCount) * 24 + sizeof(AlphaRecord) + AlphaWords(alphaWidth, alphaHeight) * 4 : 0;
    return (sizeof(GeometryRecord) + std::size_t(vertexCount) * 12 + std::size_t(triangleCount) * 12 + extra + 15) & ~std::size_t(15);
}

enum class State : std::uint32_t { Starting, Unsupported, Ready, Failed };

struct Header {
    // The game's
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t serial;         // a new payload when it changes
    std::uint32_t epoch;
    std::uint32_t geometryCount;
    std::uint32_t geometryBytes;
    std::uint32_t instanceCount;
    std::uint32_t lightCount;
    Light lights[MaxLights];    // the first ShadowLights also get shadow maps

    // The helper's, for the game's log
    State state;
    std::uint32_t seenSerial;
    std::uint32_t blasCount;
    std::uint32_t instancesBuilt; // instances in the last TLAS
    std::uint64_t blasBytes;
    std::uint64_t triangles;      // over all BLAS
    float buildMs;                // CPU time of the last payload
    std::uint32_t builds;         // BLAS built so far
    char message[200];
};
static_assert(sizeof(Header) <= HeaderBytes);

constexpr std::size_t InstancesOffset = HeaderBytes;
constexpr std::size_t GeometryOffset = InstancesOffset + MaxInstances * sizeof(InstanceRecord);
constexpr std::size_t Size = GeometryOffset + GeometryBytes;

} // namespace rt_link
