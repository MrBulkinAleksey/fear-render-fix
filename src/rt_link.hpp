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
constexpr std::uint32_t Version = 13;

constexpr std::size_t HeaderBytes = 40960;
constexpr std::size_t MaxInstances = 16384;
constexpr std::size_t GeometryBytes = 16u << 20;
constexpr std::size_t TextureBytes = 4u << 20;
constexpr std::size_t MaterialBytes = 4u << 20;
// A hit's texture: at 256 a side a near reflection off screen showed blurred textures
constexpr unsigned MaxTextureSide = 512;
constexpr unsigned MaxCubeSide = 128;
// The lamps of the level near the eye (rt_link::Light::slot): those the game drew this frame and those it drew before.
// 48 left most of a level's lamps and fill lamps out (222 known, 48 sent in an office): hits off screen got no light
// from them, the world light match made up for it from whatever was on screen, and a room off screen brightened and
// dimmed with the view. All of them fit in the trace's constant buffer (32 KB of its 64)
constexpr unsigned MaxLights = 256;
// Slots of the game's level lamp registry; the helper keeps a state per slot (rt_trace.hlsl LampStateSlots)
constexpr unsigned LightSlots = 1024;
constexpr unsigned MaxEmitters = 32;
constexpr unsigned MaxParticles = 64;
constexpr unsigned ShadowLights = 4;
constexpr unsigned ShadowFaceSize = 1024; // a fence's wire (~0.5 unit) needs ~0.1 unit a texel at 100 units
constexpr unsigned ShadowWidth = 3 * ShadowFaceSize;
constexpr unsigned ShadowHeight = 2 * ShadowFaceSize;
enum LightType : std::uint32_t { Point, Spot, Cube };
// The game drew the lamp's own lighting this frame. A lamp the game left out while surfaces in its reach are on screen
// is taken as switched off after a few frames (rt_trace.hlsl LampDark).
constexpr std::uint32_t LightDrawn = 1;
constexpr std::uint32_t LightUnstableShadow = 2;
// A fill lamp (the engine's type 2, Sikkmod's PointFill pass): no shadow, never drawn as a light of its own, so never
// voted dark either
constexpr std::uint32_t LightFill = 4;
constexpr std::uint32_t TextureSrgb = 0x80000000u;

struct Light {
    float position[3];
    float inverseRadius;
    float color[3];             // linear, before the light's distance attenuation
    std::uint32_t type;
    float projection[4][4];     // world to the native projector's texture coordinates
    float nearPlane[4];         // the signed world-space clip distance for a spot
    std::uint32_t texture;     // zero until a projector's image is available
    std::uint32_t slot;        // the level registry's slot, one up; 0 for none
    std::uint32_t generation;  // a new number whenever a slot is given to another lamp
    std::uint32_t flags;       // LightDrawn, LightUnstableShadow, LightFill
};
static_assert(sizeof(Light) == 128);

struct Emitter {
    float origin[3];
    std::uint32_t instance; // index in this payload's instance table, remapped to the TLAS index by the helper
    float edgeU[3];
    std::uint32_t primitive;
    float edgeV[3];
    float power; // approximate emissive intensity times world area, for selection; shading uses the actual texture
};
static_assert(sizeof(Emitter) == 48);

// Translucent smoke/dust/spark/flash cloud for analytical ray-sphere compositing in DXR reflections.
// alpha > 0: alpha-blended smoke/dust (opacity 0..1); alpha < 0: additive glow/sparks/muzzle flash (intensity = -alpha).
struct Particle {
    float position[3];
    float radius;
    float color[3]; // linear RGB
    float alpha;
};
static_assert(sizeof(Particle) == 32);

struct TextureRecord {
    std::uint32_t id;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t faces;         // 1 for 2D, 6 in D3D cube face order, with TextureSrgb as applicable
    // Followed by width * height * faces RGBA8 texels.
};
static_assert(sizeof(TextureRecord) == 16);

struct MaterialRecord {
    std::uint64_t geometry;
    std::uint32_t diffuse;
    std::uint32_t emissive;
    std::uint32_t triangles;
    std::uint32_t ambient;     // native ambient RGB8, or zero when that draw has no ambient constant
    std::uint32_t specular;    // the specular map (colour and gloss), for the lamps' highlights at reflection hits; 0 none
    std::uint32_t padding;
    // Followed by three float2 UVs per triangle, in BLAS primitive order.
};
static_assert(sizeof(MaterialRecord) == 32);

struct InstanceRecord {
    std::uint64_t geometry;     // GeometryRecord::key, sent in this payload or one before in the same epoch
    std::uint32_t flags;
    std::uint32_t padding;
    float objectToWorld[3][4];  // rows, as D3D12_RAYTRACING_INSTANCE_DESC::Transform
};
static_assert(sizeof(InstanceRecord) == 64);
constexpr std::uint32_t LevelInstance = 1u;
// The player's own pieces (the body the game draws for its shadow, the arms, the weapon in hand): only reflections see
// them (rt_trace.hlsl OwnBodyMask); the game casts their shadow itself
constexpr std::uint32_t OwnInstance = 2u;
constexpr std::uint32_t LevelHit = 1u << 23; // within the TLAS instance's 24-bit hit group field
constexpr std::uint32_t PropHit = 1u << 22;   // individually placed rigid object
constexpr std::uint32_t FixtureHit = 1u << 21; // a compact mesh at a lamp of this frame (rt_server.hpp LampInstanceMask)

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
constexpr std::uint32_t MaxAlphaSide = 1024;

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
    std::uint32_t shadowLightCount;
    std::uint32_t textureBytes;
    std::uint32_t materialBytes;
    std::uint32_t emitterCount;
    std::uint32_t particleCount;
    Light lights[MaxLights];    // the first shadowLightCount also get shadow maps
    Emitter emitters[MaxEmitters];
    Particle particles[MaxParticles];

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
constexpr std::size_t TexturesOffset = GeometryOffset + GeometryBytes;
constexpr std::size_t MaterialsOffset = TexturesOffset + TextureBytes;
constexpr std::size_t Size = MaterialsOffset + MaterialBytes;

} // namespace rt_link
