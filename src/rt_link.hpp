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
constexpr std::uint32_t Version = 1;

constexpr std::size_t HeaderBytes = 4096;
constexpr std::size_t MaxInstances = 16384;
constexpr std::size_t GeometryBytes = 16u << 20;

struct InstanceRecord {
    std::uint64_t geometry;     // GeometryRecord::key, sent in this payload or one before in the same epoch
    std::uint32_t flags;
    std::uint32_t padding;
    float objectToWorld[3][4];  // rows, as D3D12_RAYTRACING_INSTANCE_DESC::Transform
};
static_assert(sizeof(InstanceRecord) == 64);

// Followed by vertexCount float3 positions (object space), then triangleCount * 3 uint32 indices into them; the next
// record starts at the next multiple of 16 bytes. DynamicGeometry in triangleCount: a skinned character's pose of this
// payload, rebuilt every time it comes; one that stops coming is dropped.
struct GeometryRecord {
    std::uint64_t key;
    std::uint32_t vertexCount;
    std::uint32_t triangleCount;
};
static_assert(sizeof(GeometryRecord) == 16);

constexpr std::uint32_t DynamicGeometry = 0x80000000u;

constexpr std::size_t RecordBytes(std::uint32_t vertexCount, std::uint32_t triangleCount)
{
    triangleCount &= ~DynamicGeometry;
    return (sizeof(GeometryRecord) + std::size_t(vertexCount) * 12 + std::size_t(triangleCount) * 12 + 15) & ~std::size_t(15);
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
    std::uint32_t padding;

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
