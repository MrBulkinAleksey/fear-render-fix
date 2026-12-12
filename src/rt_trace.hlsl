// The helper's ray-traced passes, compiled by build_fsr_replay.py with dxc (cs_6_5) into rt_trace.h.
// Inline ray queries (DXR 1.1) against the top level rt_server.hpp builds from the game's scene. Everything here runs
// at half the render size ("trace texels"); every texture but the depth and the scene stays in the unordered-access
// state, read with loads (and a bilinear of four where needed), so the passes need only UAV barriers between them.
//
#include "scene_radiance.hlsli"

// Trace: raw ambient occlusion and, with wantBounce, the light bounced in. Each texel's surface is the view ray's first
// hit in the traced scene (or the depth's, where the scene lacks it); its normal from the neighbouring depths. Rays
// leave over the cosine-weighted hemisphere: the occlusion counts what they hit within reach, nearer hits weighing more;
// the bounce takes the nearest hit within a longer reach and, where that point is on screen and seen there (the depth at
// its pixel agrees), the scene's light at that pixel (squared, as the game's own bounce takes it). View 3 writes the
// alignment check instead.
// Temporal: both blended into their histories, found by taking the texel's world position into the last frame's camera;
// history whose distance from the last eye disagrees (newly seen places, moving things) is dropped.
// Spatial: a 5x5 blur of the histories that keeps to surfaces of about the same distance; also into the game's copies
// with the view depth (.a, 0 where there is no surface), which the game's indirect light upsamples.
// Reflections (wantReflection): one mirror ray per texel with a roughness-dependent hit footprint, the
// hit's light read from the same native scene copy as SSR and averaged over the full lobe's width there; Temporal resolves
// them into their own history (near-mirrors followed by their mirror image, the history clamped to this frame's
// spread, lone bright samples cut, misses only lowering the coverage), Spatial blurs them a little by roughness into
// the game's copy. The cache keeps filtered reflection hits separate from diffuse observations.
// ShadowMaps: radial depth of up to four lamps into a 3x2 cube atlas, a lamp a channel, for the lamps' own shaders.
// Show: the occlusion (views 1, 2), the bounce (view 4) or the reflections (view 5) over the left half (or all) of
// FSR's output.

struct PointLight
{
    float3 position;
    float inverseRadius;
    float3 color;
    uint type;
    row_major float4x4 projection;
    float4 nearPlane;
    uint texture;
    uint slot;       // the game's level lamp registry slot, one up (0: none)
    uint generation; // changes when the slot is given to another lamp
    uint flags;      // 1: the game drew this lamp's lighting this frame
};

struct Emitter
{
    float3 origin;
    uint instance;
    float3 edgeU;
    uint primitive;
    float3 edgeV;
    float power;
};

struct Particle
{
    float3 position;
    float radius;
    float3 color;
    float alpha; // >0 alpha-blended smoke/dust, <0 additive sparks/fire/flash
};

cbuffer Constants : register(b0)
{
    row_major float4x4 clipToWorld;
    row_major float4x4 worldToClip;
    row_major float4x4 previousWorldToClip;
    uint2 renderSize;
    uint2 traceSize;
    uint2 outputSize;
    uint frame;
    uint view;          // 1 occlusion on the left half, 2 on the whole frame, 3 the alignment check, 4 the bounce
    float reach;        // game units, the occlusion's rays
    float bias;         // game units the rays start off the surface
    uint rays;
    uint historyValid;  // 0 after a camera cut or on the first frame
    float2 jitter;      // this frame's shift of the scene in render pixels, x right and y down
    uint parity;        // which history is read (0: A, 1: B); the other is written
    uint writeGame;     // bits for Spatial's copies to the game: 1 occlusion, 2 bounce, 4 reflection
    float3 previousEye;
    uint wantBounce;
    float bounceReach;  // game units, the bounce's rays
    uint bounceRays;
    uint lightCount;
    uint shadowFaceSize;
    uint wantReflection;
    uint wantOcclusion;
    uint wantLampLight;
    uint reflectionNormalMode;
    uint colorInputs; // bit 0: native bounce input, bit 1: lit SSR input, bit 2: scene before additive lights
    uint shadowLightCount;
    uint reflectionHistoryValid;
    uint emitterCount;
    PointLight lights[256]; // rt_link::MaxLights
    Emitter emitters[32];
    float2 previousJitter;
    uint atrousStep;    // Atrous: this pass's tap spacing in trace texels (1, 2, 4, 8); after the passes, non-zero
    uint atrousPass;    // Atrous: 0-3, which buffers it reads and writes
    float reflectionFullRoughness; // a receiver smoother than this traces its own reflection ray on the full grid
    float emissiveBoost;           // the bounce's light from glowing surfaces, times this ([RayTracing] BounceEmissive)
    uint fastReflections;          // [RayTracing] FastReflections: smooth receivers in a checkerboard (ReflectionCheckerSkipped)
    uint skip;                     // live rt-skip: parts of the trace left out to measure their cost (Skip*)
    float ambientScale;            // [RayTracing] AmbientScale: the rebuilt ambient times this
    uint particleCount;
    uint effects;
    float pressure;
    Particle particles[64];        // rt_link::MaxParticles
    float4 skySettings;
    uint sceneEpoch, motionCount;
    uint2 spare;
    float4 instanceMotion[256];
};

// rt-skip bits: each leaves one part of the trace out, for a cost measurement only (the image is wrong meanwhile)
static const uint SkipViewRay = 1;          // the view ray (and the radiance cache's observations at the anchors)
static const uint SkipReflectionRay = 2;    // the reflection's ray and its hit's light
static const uint SkipReflectionNormal = 4; // the reflection normal's nine taps: the geometric normal instead
static const uint SkipLampCount = 8;        // the receivers counted for the lamps' dark votes
static const uint SkipOcclusionRays = 16;   // the occlusion's own rays
static const uint SkipBounceRays = 32;      // the bounce's hemisphere rays
static const uint SkipEmitter = 64;         // the bounce's ray to a listed emitter
static const uint SkipRadianceCache = 128;  // a hit off screen reads no radiance cache
static const uint SkipHitLight = 256;       // a hit's light: the ray alone

RaytracingAccelerationStructure scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> sceneColor : register(t2);       // the scene before FSR, RGBA
// Alpha tested geometry, indexed by InstanceID minus one (zero is solid). Each entry gives the first
// UV, first texel word, width, and height packed with AlphaRef. UVs are six floats per triangle.
ByteAddressBuffer alphaInfo : register(t3);
ByteAddressBuffer alphaUv : register(t4);
ByteAddressBuffer alphaTexels : register(t5);
ByteAddressBuffer surfaceNormals : register(t6);
Texture2D<float4> reflectionNormals : register(t7);    // bytes from the D3D9 G-buffer, BGR
ByteAddressBuffer materialData : register(t8);
Texture2D<float4> nativeColor : register(t9);       // D3D9 scene before our lighting and effects, BGR
Texture2D<float4> reflectionSource : register(t11); // exact BGR input to the SSR trace
Texture2D<float4> reflectionSpecular : register(t10); // material's specular colour and gloss, BGR and alpha
Texture2D<float4> ambientColor : register(t12);     // opaque scene before the game's additive light passes, BGR
RWTexture2D<float> occlusion : register(u0);       // the denoised occlusion
RWTexture2D<unorm float4> outputBgra : register(u1);
RWTexture2D<float> raw : register(u2);             // this frame's occlusion rays
RWTexture2D<float4> historyA : register(u3);       // x occlusion, y distance from the eye, z frames blended
RWTexture2D<float4> historyB : register(u4);
RWTexture2D<float4> gameOcclusion : register(u5);  // the occlusion with its view depth, as the game's occlusion history
RWTexture2D<float4> bounceRaw : register(u6);      // this frame's bounce rays
RWTexture2D<float4> bounceA : register(u7);        // rgb bounce; the frames and distance are the occlusion history's
RWTexture2D<float4> bounceB : register(u8);
RWTexture2D<float4> gameBounce : register(u9);     // the bounce with its view depth, as the game's bounce history
RWTexture2D<float4> reflectionRaw : register(u10);
RWTexture2D<float4> gameReflection : register(u11);
RWTexture2D<float4> gameLampShadows : register(u12);
RWTexture2D<uint> reflectionRadiance : register(u13); // per entry two words: packed light, then the frame it was stored (+1)
RWTexture2D<float4> reflectionGuide : register(u14);    // octahedral receiver normal, hit distance, roughness
RWTexture2D<float4> reflectionHistoryA : register(u15); // RGB and hit coverage
RWTexture2D<float4> reflectionHistoryB : register(u16);
RWTexture2D<float4> reflectionGeometryA : register(u17); // receiver normal, eye depth, reflected hit distance
RWTexture2D<float4> reflectionGeometryB : register(u18);
// Per registry slot 16 bytes: generation, frames judged dark, receivers counted this frame. Then a world light gain for
// reflections and one for the bounce: the screen's and the rebuilt light summed this frame, and the gain.
RWTexture2D<float4> reflectionMotion : register(u20);
RWByteAddressBuffer lampState : register(u19);

static const uint LampStateSlots = 1024;    // rt_link::LightSlots
static const uint LightDrawn = 1;           // rt_link::LightDrawn
static const uint LightFill = 4;            // rt_link::LightFill: no shadow ray, no dark vote
static const uint LampDarkFrames = 6;
static const uint LampReceiverTexels = 12;
static const uint GainOffset = LampStateSlots * 16;
static const float GainScale = 1024;

float3 WorldAt(int2 pixel, out bool valid)
{
    pixel = clamp(pixel, int2(0, 0), int2(renderSize) - 1);
    const float z = depth[pixel];
    valid = z >= 0 && z < 1;
    if (!valid) return 0;
    // D3D9 pixel centres sit on integer coordinates, as in fsr_prepare.hlsl. The depth was drawn with FSR's shift:
    // a pixel holds the surface the unshifted camera sees that many pixels the other way
    const float2 shifted = float2(pixel) - jitter;
    const float2 ndc = float2(shifted.x * (2.0 / renderSize.x) - 1, 1 - shifted.y * (2.0 / renderSize.y));
    const float4 world = mul(clipToWorld, float4(ndc, z, 1));
    valid = abs(world.w) > 1e-8 && all(isfinite(world));
    return valid ? world.xyz / world.w : 0;
}

int2 PixelOf(uint2 texel)
{
    return int2((texel * renderSize) / traceSize);
}

// The reflections' call traces at the render size (rt_server.hpp Trace): a smooth receiver gets a ray of its own, a
// rough one only at its 2x2 block's top-left pixel, the anchor, which FillReflection spreads over the rest of the block
bool FullReflectionGrid()
{
    return wantReflection != 0 && all(traceSize == renderSize);
}

bool ReflectionAnchor(uint2 texel)
{
    return !FullReflectionGrid() || all((texel & 1) == 0);
}

// The receiver's roughness from the G-buffer's specular (scene_radiance.hlsli MaterialRoughness)
float ReceiverRoughness(int2 pixel)
{
    const float4 spec = reflectionSpecular[pixel];
    float3 level = spec.rgb;
    if (reflectionNormalMode == 2) level = lerp(pow((level + 0.055) / 1.055, 2.4), level / 12.92, step(level, 0.04045));
    return MaterialRoughness(level, spec.a);
}

// The texel takes its reflection from the anchors around it: a rough receiver off the anchor of its block
bool ReflectionSkipped(uint2 texel, int2 pixel)
{
    if (ReflectionAnchor(texel) || reflectionNormalMode == 0) return false;
    return ReceiverRoughness(pixel) >= reflectionFullRoughness;
}

// FastReflections: on the full grid a smooth receiver's texel off its block's anchor traces every other frame, in a
// checkerboard (frame even: the block's diagonal texel; odd: the two beside the anchor). The anchors trace every frame
// for the rough blocks, the radiance cache and the lamp counts. A skipped texel's four neighbours all trace this frame:
// FillReflection takes its reflection from them and the history leans on its own past more (ResolveReflection). The
// reflections' trace took some 5.3 of the helper's 15 ms, most of it smooth receivers since every one has its own ray
bool ReflectionCheckerSkipped(uint2 texel, int2 pixel)
{
    if (fastReflections == 0 || !FullReflectionGrid() || ReflectionAnchor(texel) || reflectionNormalMode == 0) return false;
    if (((texel.x ^ texel.y ^ frame) & 1u) == 0) return false;
    return ReceiverRoughness(pixel) < reflectionFullRoughness;
}

float3 Eye()
{
    // Where clip w is 0 on the view axis: clip (0, 0, 1, 0) back into the world
    const float4 eye = mul(clipToWorld, float4(0, 0, 1, 0));
    return eye.xyz / eye.w;
}

uint Hash(uint value)
{
    value ^= value >> 16;
    value *= 0x7feb352d;
    value ^= value >> 15;
    value *= 0x846ca68b;
    value ^= value >> 16;
    return value;
}

float Random(inout uint state)
{
    state = Hash(state);
    return (state >> 8) * (1.0 / 16777216.0);
}

float3 Hemisphere(float3 normal, float3 tangent, float3 bitangent, float2 samplePoint)
{
    const float radius = sqrt(samplePoint.x), angle = 6.2831853 * samplePoint.y;
    return tangent * (radius * cos(angle)) + bitangent * (radius * sin(angle)) + normal * sqrt(1 - samplePoint.x);
}

float AlphaAt(uint firstWord, uint width, uint x, uint y)
{
    const uint texel = y * width + x;
    return (alphaTexels.Load((firstWord + (texel >> 2)) * 4) >> ((texel & 3) * 8)) & 255;
}

// Filter before the comparison, as the depth shader does for wrapped diffuse maps.
float MaskOpacity(uint instance, uint primitive, float2 barycentrics)
{
    if (instance == 0) return 1;
    const uint4 info = alphaInfo.Load4((instance - 1) * 16);
    const uint at = (info.x + primitive * 6) * 4;
    const float2 a = asfloat(alphaUv.Load2(at)), b = asfloat(alphaUv.Load2(at + 8)), c = asfloat(alphaUv.Load2(at + 16));
    const uint width = info.z, height = info.w & 0xffff;
    const float2 uv = a * (1 - barycentrics.x - barycentrics.y) + b * barycentrics.x + c * barycentrics.y;
    const float2 texel = frac(uv) * float2(width, height) - 0.5;
    const int2 corner = int2(floor(texel));
    const float2 weight = frac(texel);
    const uint x = corner.x < 0 ? width - 1 : uint(corner.x);
    const uint y = corner.y < 0 ? height - 1 : uint(corner.y);
    const uint nextX = x + 1 == width ? 0 : x + 1;
    const uint nextY = y + 1 == height ? 0 : y + 1;
    const float top = lerp(AlphaAt(info.y, width, x, y), AlphaAt(info.y, width, nextX, y), weight.x);
    const float bottom = lerp(AlphaAt(info.y, width, x, nextY), AlphaAt(info.y, width, nextX, nextY), weight.x);
    float value = lerp(top, bottom, weight.y);
    return value > (info.w >> 16) ? value / 255.0 : 0;
}

// Alpha tests a ray makes before it takes the next candidate as solid: dense foliage stays bounded
static const uint AlphaTestsPerRay = 24;

// The nearest hit's distance, or -1
struct HitSurface
{
    float3 normal;
    uint4 material;
    uint slot;
    bool level;
    bool prop;
    bool fixture;
    bool frontFace;
    uint instance;
    uint primitive;
    float opacity;
    float2 barycentrics;
};

// rt_server.hpp: the player's own pieces have instance mask bit 6 alone. Reflection rays take everything; every
// other ray (the view ray, occlusion, the bounce, emitters) leaves them out, as the game casts their shadow itself
static const uint OwnBodyMask = 0x40;
static const uint WorldRays = 0xff & ~OwnBodyMask;

float TraceNearest(RayDesc ray, bool readHit, bool readMaterial, out HitSurface surface, uint mask = WorldRays)
{
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, mask, ray);
    uint tests = 0;
    while (query.Proceed()) {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            (++tests > AlphaTestsPerRay || MaskOpacity(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                query.CandidateTriangleBarycentrics()) > 0))
            query.CommitNonOpaqueTriangleHit();
    }
    surface = (HitSurface)0;
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return -1;
    if (readHit) {
        surface.instance = query.CommittedInstanceIndex();
        surface.opacity = 1;
        if ((effects & 512) && mask == 0xffu && query.CommittedInstanceID() != 0) {
            surface.opacity = MaskOpacity(query.CommittedInstanceID(), query.CommittedPrimitiveIndex(),
                query.CommittedTriangleBarycentrics());
        }
        surface.frontFace = query.CommittedTriangleFrontFace();
        surface.primitive = query.CommittedPrimitiveIndex();
        const uint group = query.CommittedInstanceContributionToHitGroupIndex();
        const uint level = 1u << 23; // rt_link::LevelHit
        const uint prop = 1u << 22;  // rt_link::PropHit
        const uint fixture = 1u << 21; // rt_link::FixtureHit
        const uint slot = group & ~(level | prop | fixture);
        if (slot > 0) {
            surface.slot = slot;
            surface.level = (group & level) != 0;
            surface.prop = (group & prop) != 0;
            surface.fixture = (group & fixture) != 0;
            if (readMaterial) {
                surface.material = materialData.Load4((slot - 1) * 16);
                surface.barycentrics = query.CommittedTriangleBarycentrics();
                const uint base = wantLampLight != 0 ? surface.material.x : 0;
                const uint packed = base ? surfaceNormals.Load((base - 1 + surface.primitive) * 4) : 0;
                if (packed != 0) {
                    const float3 objectNormal = float3(packed & 255, (packed >> 8) & 255, (packed >> 16) & 255) - 128;
                    surface.normal = normalize(mul(objectNormal, (float3x3)query.CommittedWorldToObject3x4()));
                    if (dot(surface.normal, ray.Direction) > 0) surface.normal = -surface.normal;
                }
            }
        }
    }
    return query.CommittedRayT();
}

float TraceLampDepth(RayDesc ray, uint index)
{
    HitSurface unused;
    return TraceNearest(ray, false, false, unused, 1u << index);
}

// Any hit's distance (not the nearest), or -1
float TraceAny(RayDesc ray, uint mask = WorldRays)
{
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, mask, ray);
    uint tests = 0;
    while (query.Proceed()) {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            (++tests > AlphaTestsPerRay || MaskOpacity(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                query.CandidateTriangleBarycentrics()) > 0))
            query.CommitNonOpaqueTriangleHit();
    }
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : -1;
}

float RadiancePeak(float3 color)
{
    return max(color.r, max(color.g, color.b));
}

// The scene includes clipped lamp highlights and specular. Keep the low range for diffuse transport and roll off the
// peaks before a ray spreads them across a wall. Scale RGB together to retain the hit's hue.
float3 RollOffHighlight(float3 light)
{
    const float peak = RadiancePeak(light);
    const float knee = 0.25, headroom = 0.75;
    const float highlight = max(peak - knee, 0);
    const float bounded = min(peak, knee) + highlight / (1 + highlight / headroom);
    return light * (bounded / max(peak, 1e-6));
}

float3 SceneLight(int2 at, bool reflection)
{
    float3 color;
    if (reflection && (colorInputs & 2u)) color = reflectionSource[at].bgr;
    else if (colorInputs & 1u) color = nativeColor[at].bgr;
    else color = sceneColor[at].rgb;
    if (reflection) return UnpackHdrHue(color);
    const float3 light = UnpackHdr(color);
    // Only the lamps' share is rolled off where the scene before the lamps is known: a glowing panel or a bright
    // ambient surface bounces as it is, a lamp's clipped highlight on a wall no longer as a yellow stripe
    if (colorInputs & 4u) {
        const float3 beforeLamps = min(UnpackHdr(ambientColor[at].bgr), light);
        return beforeLamps + RollOffHighlight(light - beforeLamps);
    }
    return RollOffHighlight(light);
}

// The scene's light where a world point is visible. With a spread (world units across the reflected lobe at the hit,
// or the part of the hemisphere a bounce ray stands for) average the pixels around it as SSR does: four taps at that
// radius in pixels (at most 10) on the same surface, the centre counted twice. A bounce ray thus reads the light of the
// patch it represents rather than one pixel, which is most of a ray's noise.
float LightAt(float3 world, float3 eye, bool reflection, float spread, bool readAmbient, out float3 light,
    out float3 beforeLamps)
{
    light = 0;
    beforeLamps = 0;
    const float4 clip = mul(worldToClip, float4(world, 1));
    if (clip.w <= 1e-3) return 0;
    const float2 ndc = clip.xy / clip.w;
    // Back to the shifted pixel the depth and scene were drawn at
    const float2 pixel = float2((ndc.x + 1) * 0.5 * renderSize.x, (1 - ndc.y) * 0.5 * renderSize.y) + jitter;
    const int2 at = int2(round(pixel));
    if (any(at < 0) || any(at >= int2(renderSize))) return 0;
    bool valid;
    const float3 seen = WorldAt(at, valid);
    const float expected = length(world - eye);
    const float tolerance = reflection ? max(2, 0.01 * expected) : 0.03 * expected + 4;
    const float mismatch = abs(length(seen - eye) - expected);
    if (!valid || mismatch > tolerance) return 0;
    if (readAmbient && mismatch <= max(2, 0.01 * expected)) beforeLamps = UnpackHdr(ambientColor[at].bgr);
    light = SceneLight(at, reflection);
    // A reflection's hit at least a pixel either way: one trace texel covers two
    const float radius = reflection ? clamp(spread * length(worldToClip[1].xyz) * renderSize.y / clip.w, 1.0, 10.0) :
        min(10.0, spread * length(worldToClip[1].xyz) * renderSize.y / clip.w);
    [branch] if (radius >= 0.75) {
        float3 sum = light * 2;
        float weight = 2;
        [unroll] for (int i = 0; i < 4; ++i) {
            const float2 axis = i < 2 ? float2(1, 0) : float2(0, 1);
            const int2 tap = int2(round(pixel + axis * ((i & 1) ? -radius : radius)));
            if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
            bool tapValid;
            const float3 tapSeen = WorldAt(tap, tapValid);
            const float w = tapValid ? saturate(1 - abs(length(tapSeen - eye) - expected) / max(4, 0.015 * expected)) : 0;
            sum += SceneLight(tap, reflection) * w;
            weight += w;
        }
        light = sum / weight;
    }
    // The composite already fades SSR confidence at the viewport edge. A depth-matched DXR hit
    // there still has a measured color, including at the last visible pixel.
    return 1;
}

// The texel indexes the low 20 bits of the key. Its 13-bit tag carries all remaining bits plus an empty sentinel,
// alongside symmetric 6:6:6 display RGB (6:7:6 rounded bright cached whites higher in G near PackHdr's 1.04 asymptote,
// turning cached highlights mint green). Update them atomically so concurrent stores cannot pair different colours and tags.
uint RadianceKey(int3 cell, HitSurface surface, float3 fallbackNormal)
{
    const float3 n = dot(surface.normal, surface.normal) > 0.5 ? surface.normal : fallbackNormal;
    const int3 nb = clamp(int3(round(n * 2)), -2, 2);
    const uint normalId = uint(nb.x + 2) + uint(nb.y + 2) * 5u + uint(nb.z + 2) * 25u;
    return Hash(asuint(cell.x) * 73856093u ^ asuint(cell.y) * 19349663u ^ asuint(cell.z) * 83492791u ^
        Hash(surface.slot * 65537u + normalId * 17u + (surface.frontFace ? 0x9e3779b9u : 0u)));
}

// Reflection hits may store a roughness-filtered observation. Keep those out of the diffuse cache.
uint2 RadianceTexel(uint key, uint table)
{
    return uint2((key & 1023u) * 2, ((key >> 10) & 1023u) + table * 1024u);
}

// An entry counts fully for RadianceLife frames after it was stored, then fades out over as many again. The table was
// cleared a band of rows a frame (every row once in 256 frames): the entries of a room just off screen, spread over the
// table by their hash, dropped out one by one, and its reflection went blotched before it went to the world's light
static const uint RadianceLife = 1200;

uint RadianceTag(uint key)
{
    return 1 + (key >> 20);
}

void StoreRadiance(uint key, float3 color, uint table)
{
    // HDR light, packed as the scene is; the reflections' table (light over albedo) is scaled by 1/16 so bright
    // specular highlights on dark metal (up to 25 / 0.08 ≈ 312) do not clip at 64 and turn pale when read from cache
    const float3 encoded = PackHdr(table == 1 ? color * 0.0625 : color);
    const uint3 rgb = uint3(round(saturate(encoded) * 63.0));
    const uint packed = (RadianceTag(key) << 18) | (rgb.b << 12) | (rgb.g << 6) | rgb.r;
    const uint2 at = RadianceTexel(key, table);
    uint unused;
    InterlockedExchange(reflectionRadiance[at], packed, unused);
    reflectionRadiance[at + uint2(1, 0)] = frame + 1;
}

// The entry's weight: 0 for another key's entry or none, 1 while fresh, falling to 0 as it ages
float ReadRadiance(uint key, uint table, out float3 color)
{
    const uint2 at = RadianceTexel(key, table);
    // A plain load: a 32-bit word is never torn, and an entry another thread replaces this frame is as good either way
    // (a hit off screen reads up to four cells, each an atomic before)
    const uint packed = reflectionRadiance[at];
    const float3 rgb = float3(packed & 63, (packed >> 6) & 63, (packed >> 12) & 63) / 63.0;
    color = UnpackHdr(rgb) * (table == 1 ? 16.0 : 1.0);
    if ((packed >> 18) != RadianceTag(key)) return 0;
    const uint stored = reflectionRadiance[at + uint2(1, 0)];
    if (stored == 0) return 0;
    // Reflection cache entries stay valid until refreshed on screen or cleared on a cut: aging them out cell by cell
    // dissolved off-screen highlights into ragged patches and then erased them while standing still.
    if (table == 1) return 1;
    const uint age = frame + 1 - stored;
    return age >= 2 * RadianceLife ? 0 : 1 - saturate(float(int(age) - int(RadianceLife)) / RadianceLife);
}

float3 DecodeSrgb(float3 value)
{
    const float3 decoded = pow((value + 0.055) / 1.055, 2.4);
    return lerp(decoded, value / 12.92, step(value, 0.04045));
}

float3 TexturePixel(uint4 info, uint face, uint2 pixel)
{
    const uint packed = materialData.Load(info.x + 4 * (pixel.x + info.y * (pixel.y + info.z * face)));
    const float3 value = float3(packed & 255, (packed >> 8) & 255, (packed >> 16) & 255) / 255.0;
    return (info.w & 0x80000000u) ? DecodeSrgb(value) : value;
}

float3 SampleMaterial(uint texture, uint face, float2 uv, bool wrap)
{
    // The texture table follows 65536 surface records in the shared GPU buffer.
    const uint4 info = materialData.Load4((65536 + texture - 1) * 16);
    if (face >= (info.w & 0x7fffffffu)) return 0;
    const int2 extent = int2(info.yz);
    const float2 texel = (wrap ? frac(uv) : saturate(uv)) * extent - 0.5;
    const int2 corner = int2(floor(texel));
    const float2 weight = frac(texel);
    int2 a = clamp(corner, 0, extent - 1), b = clamp(corner + 1, 0, extent - 1);
    if (wrap) {
        a = int2(corner.x < 0 ? extent.x - 1 : corner.x, corner.y < 0 ? extent.y - 1 : corner.y);
        b = int2(a.x + 1 == extent.x ? 0 : a.x + 1, a.y + 1 == extent.y ? 0 : a.y + 1);
    }
    return lerp(lerp(TexturePixel(info, face, a), TexturePixel(info, face, int2(b.x, a.y)), weight.x),
        lerp(TexturePixel(info, face, int2(a.x, b.y)), TexturePixel(info, face, b), weight.x), weight.y);
}

// A material texture's colour and alpha, wrapped, face 0 (a specular map: colour and gloss)
float4 SampleMaterial4(uint texture, float2 uv)
{
    const uint4 info = materialData.Load4((65536 + texture - 1) * 16);
    if ((info.w & 0x7fffffffu) == 0) return 0;
    const int2 extent = int2(info.yz);
    const float2 texel = frac(uv) * extent - 0.5;
    const int2 corner = int2(floor(texel));
    const float2 weight = frac(texel);
    const int2 a = int2(corner.x < 0 ? extent.x - 1 : corner.x, corner.y < 0 ? extent.y - 1 : corner.y);
    const int2 b = int2(a.x + 1 == extent.x ? 0 : a.x + 1, a.y + 1 == extent.y ? 0 : a.y + 1);
    float4 corners[4];
    int2 at[4] = {a, int2(b.x, a.y), int2(a.x, b.y), b};
    [unroll]
    for (uint k = 0; k < 4; ++k) {
        const uint packed = materialData.Load(info.x + 4 * (uint(at[k].x) + info.y * uint(at[k].y)));
        float3 value = float3(packed & 255, (packed >> 8) & 255, (packed >> 16) & 255) / 255.0;
        if (info.w & 0x80000000u) value = DecodeSrgb(value);
        corners[k] = float4(value, (packed >> 24) / 255.0);
    }
    return lerp(lerp(corners[0], corners[1], weight.x), lerp(corners[2], corners[3], weight.x), weight.y);
}

float2 SurfaceUv(HitSurface surface)
{
    const uint offset = surface.material.y + surface.primitive * 24;
    const float2 a = asfloat(materialData.Load2(offset)), b = asfloat(materialData.Load2(offset + 8)),
        c = asfloat(materialData.Load2(offset + 16));
    const float2 t = surface.barycentrics;
    return a * (1 - t.x - t.y) + b * t.x + c * t.y;
}

void CubeCoordinates(float3 direction, out uint face, out float2 uv)
{
    const float3 axis = abs(direction);
    if (axis.x >= max(axis.y, axis.z)) {
        face = direction.x > 0 ? 0 : 1;
        uv = float2(direction.x > 0 ? -direction.z : direction.z, -direction.y) / axis.x;
    } else if (axis.y >= axis.z) {
        face = direction.y > 0 ? 2 : 3;
        uv = float2(direction.x, direction.y > 0 ? direction.z : -direction.z) / axis.y;
    } else {
        face = direction.z > 0 ? 4 : 5;
        uv = float2(direction.z > 0 ? direction.x : -direction.x, -direction.y) / axis.z;
    }
    uv = uv * 0.5 + 0.5;
}

float3 ProjectedColor(PointLight light, float3 world)
{
    if (light.type == 0) return light.color;
    const float4 worldPosition = float4(world, 1);
    if (light.texture == 0) {
        // No projector image (an engine lamp the game has not drawn yet): a cube its plain colour, a spot a cone that
        // fades over the outer quarter
        if (light.type != 1) return light.color;
        const float4 projected = mul(light.projection, worldPosition);
        if (projected.w <= 1e-4 || dot(light.nearPlane, worldPosition) < 0) return 0;
        return light.color * saturate((1 - length(projected.xy / projected.w * 2 - 1)) * 4);
    }
    const float4 projected = mul(light.projection, worldPosition);
    if (light.type == 1) {
        if (projected.w <= 1e-4 || dot(light.nearPlane, worldPosition) < 0) return 0;
        const float2 uv = projected.xy / projected.w;
        if (any(uv < 0) || any(uv > 1)) return 0;
        return light.color * SampleMaterial(light.texture, 0, uv, false);
    }
    if (dot(projected.xyz, projected.xyz) <= 1e-8) return 0;
    uint face;
    float2 uv;
    CubeCoordinates(projected.xyz, face, uv);
    return light.color * SampleMaterial(light.texture, face, uv, false);
}

// A registry lamp the game has not drawn for LampDarkFrames frames while surfaces in its reach were on screen: switched
// off (or never lighting anything the game shows), so the rays leave it out too until the game draws it again.
bool LampDark(PointLight light)
{
    if (light.slot == 0 || light.slot > LampStateSlots || (light.flags & (LightDrawn | LightFill)) != 0) return false;
    const uint2 state = lampState.Load2((light.slot - 1) * 16);
    return state.x == light.generation && state.y >= LampDarkFrames;
}

// Whether a lamp would light this point: within most of its radius, facing it, inside a spot's cone
bool LampReaches(PointLight light, float3 world, float3 normal)
{
    const float3 direction = light.position - world;
    const float distance = length(direction);
    if (distance * light.inverseRadius >= 0.85 || dot(normal, direction) <= 0.2 * distance) return false;
    if (light.type != 1) return true;
    const float4 worldPosition = float4(world, 1);
    const float4 projected = mul(light.projection, worldPosition);
    if (projected.w <= 1e-4 || dot(light.nearPlane, worldPosition) < 0) return false;
    const float2 uv = projected.xy / projected.w;
    return all(uv > 0.05) && all(uv < 0.95);
}

#include "rt_grid.hlsli"

// A visible surface within the reach of a lamp the game left out this frame: Temporal counts the lamp's frames dark
void CountLampReceivers(float3 world, float3 normal)
{
    const uint grid = GridAddress(world);
    [loop]
    for (uint i = NextLight(grid, 0); i < lightCount; i = NextLight(grid, i + 1)) {
        const PointLight light = lights[i];
        if (light.slot == 0 || light.slot > LampStateSlots || (light.flags & (LightDrawn | LightFill)) != 0) continue;
        uint unused;
        if (LampReaches(light, world, normal)) lampState.InterlockedAdd((light.slot - 1) * 16 + 8, 1, unused);
    }
}

// Once a frame per listed lamp, after Trace: drawn resets its dark frames, left out with receivers on screen adds one
void UpdateLampState(uint index)
{
    const PointLight light = lights[index];
    if (light.slot == 0 || light.slot > LampStateSlots) return;
    const uint at = (light.slot - 1) * 16;
    const uint4 state = lampState.Load4(at);
    const bool same = state.x == light.generation;
    uint dark = same ? state.y : 0;
    if ((light.flags & (LightDrawn | LightFill)) != 0) dark = 0;
    else if (same && state.z >= LampReceiverTexels) dark = min(dark + 1, 255u);
    lampState.Store4(at, uint4(light.generation, dark, 0, 0));
}

float Luma(float3 color)
{
    return dot(color, float3(0.2126, 0.7152, 0.0722));
}

// The light rebuilt from the world (texture, native ambient, lamps) brought to what the screen shows for the same
// surfaces, measured where a hit is both on screen and rebuilt, so a hit off screen is as bright as the same hit on
// screen: screen = gain x rebuilt + albedo x ambient. The ambient stands for the light the rebuild lacks (Sikkmod's
// ambient and fill lights, lamps out of the list): it is measured on samples the rebuild leaves unlit, the gain on the
// rest after the ambient's share. Per table (0 the bounce, 1 reflections, HitRadiance's table) 64 bytes of this
// frame's sums, then a copy of the last frame's for the helper's log:
//   0 screen (lit), 4 rebuilt (lit), 8 screen (unlit), 12 albedo (unlit), 16 gain, 20 ambient, 24 lit samples,
//   28 unlit samples, 32 off-screen hits rebuilt (one in sixteen), 36 of them black, 40 albedo (lit), and of the
//   sampled hits: 44 all, 48 on screen, 52 with a diffuse map, 56 with a surface normal, 60 emissive
static const uint GainReport = GainOffset + 128;

// The world light off screen against the screen: 1, as RebuiltLight follows Sikkmod's formulas (UpdateGains keeps the
// measured ratio for the log only)
float WorldGain(uint table)
{
    return 1;
}

float WorldAmbient(uint table)
{
    const float ambient = asfloat(lampState.Load(GainOffset + table * 64 + 20));
    return ambient > 0 && ambient < 4 ? ambient : 0;
}

void AddGainSample(uint table, float3 screen, float3 rebuilt, float3 albedo)
{
    const uint at = GainOffset + table * 64;
    const float a = min(Luma(screen), 16.0), b = min(Luma(rebuilt), 16.0), c = saturate(Luma(albedo));
    uint unused;
    if (b < 0.002) {
        lampState.InterlockedAdd(at + 8, uint(a * GainScale), unused);
        lampState.InterlockedAdd(at + 12, uint(c * GainScale), unused);
        lampState.InterlockedAdd(at + 28, 1, unused);
    } else {
        lampState.InterlockedAdd(at, uint(a * GainScale), unused);
        lampState.InterlockedAdd(at + 4, uint(b * GainScale), unused);
        lampState.InterlockedAdd(at + 40, uint(c * GainScale), unused);
        lampState.InterlockedAdd(at + 24, 1, unused);
    }
}

// After Trace: this frame's measurements ease the ambient and the gain (5 % a frame) once enough was summed
void UpdateGains()
{
    [unroll]
    for (uint table = 0; table < 2; ++table) {
        // Each call matches only its own table (0 the bounce, 1 the reflections): the diffuse call, after the
        // reflections', reset the reflections' sums and reported them empty ("sampled hits 0") every time
        if (table == 0 ? wantBounce == 0 : wantReflection == 0) continue;
        const uint at = GainOffset + table * 64;
        const uint4 first = lampState.Load4(at);
        const uint4 counts = lampState.Load4(at + 24);   // lit, unlit, off-screen, black
        const uint albedoLit = lampState.Load(at + 40);
        float ambient = WorldAmbient(table);
        float gain = asfloat(lampState.Load(at + 16)); // the measured ratio, kept for the log
        if (!(gain >= 0 && gain <= 64)) gain = 1;
        if (first.w >= uint(4 * GainScale)) ambient = lerp(ambient, clamp(float(first.z) / float(first.w), 0.0, 2.0), 0.05);
        // The screen over the rebuilt light where both are known, reported only: the rebuilt light follows Sikkmod's own
        // formulas now, and any gain matched to what is on screen follows the view (in game 3.5 with a lit room and its
        // highlights in view, 0.9 in the corridor round the corner), so a reflection off screen brightened and dimmed
        // as the player walked. The light off screen keeps gain 1; it lacks the screen's specular highlights
        if (first.y >= uint(8 * GainScale)) gain = lerp(gain, clamp(float(first.x) / float(first.y), 0.0, 64.0), 0.05);
        lampState.Store4(GainReport + table * 64, first);
        lampState.Store4(GainReport + table * 64 + 16, uint4(asuint(gain), asuint(ambient), counts.x, counts.y));
        const uint4 hits = lampState.Load4(at + 44);
        const uint emissiveHits = lampState.Load(at + 60);
        lampState.Store4(GainReport + table * 64 + 32, uint4(counts.z, counts.w, albedoLit, hits.x));
        lampState.Store4(GainReport + table * 64 + 48, uint4(hits.y, hits.z, hits.w, emissiveHits));
        lampState.Store4(at, uint4(0, 0, 0, 0));
        lampState.Store4(at + 16, uint4(asuint(gain), asuint(ambient), 0, 0)); // WorldGain reads 1 regardless
        lampState.Store4(at + 32, uint4(0, 0, 0, 0));
        lampState.Store4(at + 48, uint4(0, 0, 0, 0));
    }
}

// Whether a spot's cone reaches the point at all (its projector image aside): the bound's ranking skips spots aimed
// elsewhere without reading their image
bool SpotCovers(PointLight light, float3 world)
{
    if (light.type != 1) return true;
    const float4 worldPosition = float4(world, 1);
    const float4 projected = mul(light.projection, worldPosition);
    if (projected.w <= 1e-4 || dot(light.nearPlane, worldPosition) < 0) return false;
    const float2 uv = projected.xy / projected.w;
    return all(uv >= 0) && all(uv <= 1);
}

// A lamp's highlight at a reflection hit, per unit of its light times the cosine (what colors[] hold): GGX with
// height-correlated Smith visibility and Schlick's Fresnel; spec is F0 and roughness, a negative roughness none
float3 Highlight(float3 normal, float3 view, float3 toLight, float4 spec)
{
    if (spec.a < 0) return 0;
    const float3 l = normalize(toLight);
    const float3 h = normalize(l + view);
    const float nl = saturate(dot(normal, l)), nv = saturate(dot(normal, view));
    if (nl <= 0 || nv <= 0) return 0;
    const float nh = saturate(dot(normal, h)), vh = saturate(dot(view, h));
    const float a = max(spec.a * spec.a, 0.002), a2 = a * a;
    const float q = nh * nh * (a2 - 1) + 1;
    const float d = a2 / (3.14159265 * q * q);
    const float visibility = 0.5 / (nl * sqrt(nv * nv * (1 - a2) + a2) + nv * sqrt(nl * nl * (1 - a2) + a2));
    const float3 fresnel = spec.rgb + (1 - spec.rgb) * pow(1 - vh, 5);
    return min(d * visibility, 64.0) * fresnel;
}

// A lamp's light at a point before its image and shadow (Karis falloff over the distance in metres, cosine, as
// Sikkmod's punctual lights): its brightest channel for ranking, 0 out of reach or facing away
float LampBound(uint index, float3 world, float3 normal, out float attenuated)
{
    attenuated = 0;
    const float4 sphere = float4(lights[index].position, lights[index].inverseRadius);
    const float3 direction = sphere.xyz - world;
    const float distanceSquared = dot(direction, direction);
    if (distanceSquared * sphere.w * sphere.w >= 1 || distanceSquared <= 24 * 24) return 0;
    const float facing = dot(normal, direction);
    if (facing <= 0) return 0;
    const float distance = sqrt(distanceSquared);
    const float normalized = distance * sphere.w;
    const float cosine = saturate(facing / distance);
    const float falloff = 1 - normalized * normalized * normalized * normalized;
    const float meters = distance * 0.01;
    attenuated = cosine * falloff * falloff / ((meters * meters + 2) * sphere.w * 100);
    const float3 color = lights[index].color;
    return max(color.r, max(color.g, color.b)) * attenuated;
}

// Whether a lamp is in sight of the point, by a shadow ray
bool LampVisible(uint index, float3 world, float3 normal)
{
    RayDesc shadow;
    shadow.Origin = world + normal * 1.5;
    const float3 toLight = lights[index].position - shadow.Origin;
    const float distance = length(toLight);
    shadow.Direction = toLight / distance;
    shadow.TMin = 0;
    shadow.TMax = max(0, distance - 20);
    // The first six lamps have their fixtures left out of their rays by an instance mask bit each (rt_server.hpp
    // FixtureLights)
    if (index < 6) return TraceAny(shadow, 1u << index) < 0;
    // The others have no bit: a hit on a lamp fixture (FixtureHit) within 150 units of the lamp, or on anything within
    // 64, is passed through, up to twice. They stopped 48 units short instead, and the shade of a hanging ceiling lamp still took the ray: the
    // lamps the game draws come first in the list, so a conference room's lamp lit its walls while in view and went
    // dark in their reflection once the player stepped round the corner and it fell past the sixth
    [loop]
    for (uint pass = 0; pass < 3; ++pass) {
        HitSurface surface;
        const float hit = TraceNearest(shadow, true, false, surface, 0x80u);
        if (hit < 0) return true;
        // A fixture near its lamp, or anything within 64 units of the lamp (a shade that is part of the level, with no
        // glow of its own, is not marked a fixture)
        if (distance - hit > (surface.fixture ? 150 : 64)) return false;
        shadow.TMin = hit + 0.5;
        if (shadow.TMin >= shadow.TMax) return true;
    }
    return false;
}

#include "rt_reservoir.hlsli"

// The lamps' light at a hit, as the game's passes sum it (linear): fill lamps as they are, the two brightest lamps with
// a shadow ray each, and every other lamp in reach through one of them drawn in proportion to its light, that light
// (image and shadow ray) over the chance it had: on average the sum of all of them. Two lamps alone left a room lit by
// a row of ceiling lamps off screen at a third of its light (the screen over the rebuilt light some 3.5 there, against
// 1 to 1.5 in a corridor). The lamps are ranked by an upper bound first (plain colour times falloff; the image only
// darkens it), and the images read for the four best only
// view: towards the ray's origin; spec: the hit material's F0 and roughness for the lamps' highlights (reflections), a
// negative roughness for none
float3 LampRadiance(float3 world, float3 normal, float3 albedo, bool reflection, float3 view, float4 spec)
{
    if (dot(normal, normal) < 0.5) return 0;
    uint4 best = 0;
    float4 rank = 0;
    float4 bound = 0;
    float attenuations[4] = {0, 0, 0, 0};
    float3 fill = 0;
    uint state = Hash(asuint(world.x) ^ Hash(asuint(world.y) ^ Hash(asuint(world.z) ^ (frame * 0x9e3779b9u))));
    float reservoirTotal = 0, chosenBound = 0, chosenAttenuated = 0;
    uint chosen = 0xffffffffu;
    const uint grid = GridAddress(world);
    [loop]
    for (uint i = NextLight(grid, 0); i < lightCount; i = NextLight(grid, i + 1)) {
        // A fill lamp as Sikkmod's PointFill pass lights it (sikk_lighting.fxh EvaluateFillLights, FEAR build): its
        // colour normalised to at most 1 (GetNormalizedLightColor), ((1 - x) / (1 + x))^2 with x the squared distance
        // over the radius (CalcDistanceAttenuation), wrapped diffuse ((cos / 2 + 1 / 2)^2, GetFillDiffuse, so it reaches
        // round to the back) and the albedo without 1/pi. No shadow, as in the game. Lit as a point lamp (Karis falloff
        // over the distance in metres, cosine, 1/pi) the fills came out some ten times too dark
        if (lights[i].flags & LightFill) {
            const float3 direction = lights[i].position - world;
            const float distanceSquared = dot(direction, direction);
            const float x = distanceSquared * lights[i].inverseRadius * lights[i].inverseRadius;
            if (x >= 1 || distanceSquared <= 24 * 24) continue;
            const float falloff = (1 - x) / (1 + x);
            const float wrap = saturate(dot(normal, direction) * rsqrt(distanceSquared) * 0.5 + 0.5);
            const float3 color = lights[i].color;
            fill += color / max(1, max(color.r, max(color.g, color.b))) * (falloff * falloff * wrap * wrap);
            continue;
        }
        float attenuated;
        float score = LampBound(i, world, normal, attenuated);
        if (score <= 0) continue;
        const PointLight light = lights[i];
        if (!SpotCovers(light, world) || LampDark(light)) continue;
        uint index = i;
        if (score > bound[3]) {
            [unroll]
            for (uint j = 0; j < 4; ++j) {
                if (score <= bound[j]) continue;
                const uint nextIndex = best[j];
                const float nextScore = bound[j];
                const float nextAttenuated = attenuations[j];
                best[j] = index;
                bound[j] = score;
                attenuations[j] = attenuated;
                index = nextIndex;
                score = nextScore;
                attenuated = nextAttenuated;
            }
        }
        // Any lamp not in the top four (either below bound[3] or evicted from it) enters the reservoir in one pass.
        if (score > 0) {
            reservoirTotal += score;
            if (Random(state) * reservoirTotal < score) {
                chosen = index;
                chosenBound = score;
                chosenAttenuated = attenuated;
            }
        }
    }
    // The candidates' real light with their images, best first
    float3 colors[4] = {(float3)0, (float3)0, (float3)0, (float3)0};
    [unroll]
    for (uint c = 0; c < 4; ++c) {
        if (bound[c] <= 0) continue;
        colors[c] = ProjectedColor(lights[best[c]], world) * attenuations[c];
        rank[c] = max(colors[c].r, max(colors[c].g, colors[c].b));
    }
    [unroll]
    for (uint a = 0; a < 3; ++a) {
        [unroll]
        for (uint b = 0; b < 3 - a; ++b) {
            if (rank[b + 1] <= rank[b]) continue;
            const float r = rank[b];
            rank[b] = rank[b + 1];
            rank[b + 1] = r;
            const uint k = best[b];
            best[b] = best[b + 1];
            best[b + 1] = k;
            const float bn = bound[b];
            bound[b] = bound[b + 1];
            bound[b + 1] = bn;
            const float at = attenuations[b];
            attenuations[b] = attenuations[b + 1];
            attenuations[b + 1] = at;
            const float3 col = colors[b];
            colors[b] = colors[b + 1];
            colors[b + 1] = col;
        }
    }
    float3 result = 0, highlight = 0;
    [unroll]
    for (uint selected = 0; selected < 2; ++selected)
        if (rank[selected] > 0.0001 && LampVisible(best[selected], world, normal)) {
            result += colors[selected];
            highlight += colors[selected] * Highlight(normal, view, lights[best[selected]].position - world, spec);
        }
    // Fold slots 2 and 3 (unshadowed top-4 runners-up) into the reservoir so every lamp beyond the top two is estimated.
    [unroll]
    for (uint extra = 2; extra < 4; ++extra) {
        if (bound[extra] > 0) {
            reservoirTotal += bound[extra];
            if (Random(state) * reservoirTotal < bound[extra]) {
                chosen = best[extra];
                chosenBound = bound[extra];
                chosenAttenuated = attenuations[extra];
            }
        }
    }
    if ((effects & 8) && chosen != 0xffffffffu)
        ReuseLamp(world, normal, best.xy, state, chosen, chosenBound, chosenAttenuated, reservoirTotal);
    if (chosen != 0xffffffffu && LampVisible(chosen, world, normal)) {
        const float3 color = ProjectedColor(lights[chosen], world) * (chosenAttenuated * reservoirTotal / chosenBound);
        result += color;
        highlight += color * Highlight(normal, view, lights[chosen].position - world, spec);
    }
    // Match lighting.fxh EvaluateDirectLight's hue-preserving specular rolloff so off-screen wall highlights in
    // reflections do not glare far brighter than on-screen walls.
    highlight *= 0.15;
    highlight /= (1.0 + RadiancePeak(highlight) * 1.2);
    // Linear light, as the game's passes sum it: RebuiltLight brings it to the screen's scale
    return result * (albedo / 3.14159265) + highlight + fill * albedo;
}

// A hit's light from the world: its diffuse map (or grey) times the native ambient (reflections) and the lamps
float3 RebuiltLight(HitSurface surface, float3 world, float2 uv, bool reflection, float3 view, out float3 albedo)
{
    const uint diffuse = surface.material.z & 0xffffu;
    // The object's own ambient for both tables (Sikkmod's ambient pass: the albedo times its vObjectLightColor, clamped
    // up to 0.12/0.13/0.14, in linear). The bounce left it to the world light match's ambient, a constant that followed
    // whatever was on screen
    const uint ambient = surface.material.w & 0xffffu; // RGB565 (rt_server.hpp), the specular map's slot above it
    // A material whose ambient constant was not read gets Sikkmod's floor, as the game draws it (MIN_AMBIENT): left
    // black, some 40 % of the hits had no rebuilt light at all, and the world light match fitted an ambient for them
    // that swallowed the lamps' share
    albedo = diffuse ? SampleMaterial(diffuse, 0, uv, true) : 0.18;
    float3 rebuilt = 0;
    {
        const float3 tint = ambient ? float3(ambient & 31, (ambient >> 5) & 63, (ambient >> 11) & 31) / float3(31, 63, 31) :
            float3(0.12, 0.13, 0.14);
        // Approximate the native ambient pass from the material and its own ambient colour.
        // Sikkmod's ambient pass lights by the object's environment map scaled to its ambient colour (cI = colour times
        // pi over the map's average), along the normal and a bent normal, each times e to its luma: several times the
        // albedo times the colour, which alone left a room lit mostly by its ambient dark off screen
        rebuilt += albedo * DecodeSrgb(tint) * ambientScale;
    }
    // The lamps' highlights at a reflection hit, from its specular map as the composite reads the G-buffer's (F0 from the
    // level squared, at most 0.65; roughness as MaterialRoughness). Without them a lit room off screen lacked the
    // highlights the screen showed. FEAR's white placeholder map (level and gloss near 1) is the default material, as
    // MatteSpecularPlaceholder draws it
    float4 spec = -1;
    const uint specularSlot = surface.material.w >> 16;
    if (reflection && specularSlot && wantLampLight != 0) {
        const float4 texel = SampleMaterial4(specularSlot, uv);
        float3 level = texel.rgb;
        float gloss = texel.a;
        if (max(level.r, max(level.g, level.b)) >= 0.9 && gloss >= 0.98) {
            level = 0.2;
            gloss = 0.15;
        }
        const float peak = max(level.r, max(level.g, level.b));
        const float fromPower = clamp(rsqrt(max(64.0 * saturate(gloss), 1.0) + 1.0), 0.08, 0.85);
        const float fromLevel = lerp(0.85, 0.14, saturate(peak * 2.0));
        spec = float4(min(level * level * 0.75, 0.70), max(fromPower, fromLevel));
    }
    // Skinned characters have no per-frame triangle normals (rt_server.hpp BuildPose): fall back to the incoming
    // view direction so off-screen characters in reflections still receive lamp and fill light instead of going black.
    const float3 lampNormal = dot(surface.normal, surface.normal) > 0.5 ? surface.normal : view;
    if (wantLampLight != 0) rebuilt += LampRadiance(world, lampNormal, albedo, reflection, view, spec);
    // On the screen's scale, expanding by peak (matching UnpackHdrHue) so warm off-screen highlights do not get a
    // saturated orange rim when compressed back by peak on rough receivers.
    const float3 clamped = saturate(rebuilt);
    return clamped / (1.04 - RadiancePeak(clamped));
}

// A lamp's own fixture glows at its regular strength: the gain is for vending machines, screens and signs. The
// helper marks fixtures by the meshes themselves (a distance from every lamp also took the flashlight at the eye and
// a lit panel under a ceiling lamp)
float EmissionGain(bool fixture)
{
    return fixture ? 1 : emissiveBoost;
}

// The albedo the reflections' radiance table divides the screen's colour by, and multiplies back where it is read
float3 CacheAlbedo(HitSurface surface)
{
    const uint diffuse = surface.material.z & 0xffffu;
    return max(diffuse && surface.material.z ? SampleMaterial(diffuse, 0, SurfaceUv(surface), true) : 0.18, 0.08);
}

float3 FixtureGlow(float3 world, float3 normal)
{
    const bool hasNormal = dot(normal, normal) > 0.5;
    float3 glow = 0;
    const uint grid = GridAddress(world);
    [loop]
    for (uint i = NextLight(grid, 0); i < lightCount; i = NextLight(grid, i + 1)) {
        if ((lights[i].flags & LightFill) || LampDark(lights[i])) continue;
        const float3 toLight = lights[i].position - world;
        const float dist = length(toLight);
        if (dist >= 65.0) continue;
        // Only the lamp-facing side of the fixture glows; the opaque shade/housing facing away stays dark.
        const float facing = hasNormal ? saturate(dot(normal, toLight / max(dist, 1e-3))) : 1.0;
        if (facing <= 0.05) continue;
        const float w = smoothstep(65.0, 12.0, dist) * facing;
        glow = max(glow, min(lights[i].color * (w * 0.22), 0.45));
    }
    return glow;
}

// spreadPerUnit: the reflected lobe or diffuse ray footprint per unit of hit distance
float3 HitRadiance(RayDesc ray, float3 eye, bool reflection, float spreadPerUnit, out float hit, out float3 displacement, out float opacity)
{
    opacity = 1;
    displacement = 0;
    HitSurface surface;
    hit = TraceNearest(ray, true, true, surface, reflection ? 0xffu : WorldRays);
    if (hit < 0 || (skip & SkipHitLight)) return 0;
    opacity = surface.opacity;
    if (reflection && !surface.level && !surface.prop) {
        [loop] for (uint m = 0; m < motionCount; ++m)
            if (uint(instanceMotion[m].w) == surface.instance) displacement = instanceMotion[m].xyz;
    }
    const float3 world = ray.Origin + ray.Direction * hit;
    const uint emissive = surface.material.z >> 16;
    const uint diffuse = surface.material.z & 0xffffu;
    const bool readAmbient = !reflection && !surface.fixture && diffuse && !emissive &&
        emissiveBoost > 1 && (colorInputs & 4u) != 0;
    float3 shown, beforeLamps;
    const float visible = LightAt(world, eye, reflection, hit * spreadPerUnit, readAmbient, shown, beforeLamps);
    const uint table = reflection ? 1 : 0;
    float confidence = visible;
    float3 measured = shown * visible;
    if ((colorInputs & 1u) && (surface.level || surface.prop) && !(skip & SkipRadianceCache)) {
        const float cellStep = reflection ? 2.0 : 6.0;
        const float3 cellPosition = world / cellStep;
        const int3 cell = int3(round(cellPosition));
        const uint key = RadianceKey(cell, surface, -ray.Direction);
        // The reflections' table keeps the light falling on a cell (the screen's colour over the hit's own albedo), not
        // the colour: read back times the albedo where the ray lands, a reflection off screen keeps its texture. As
        // colour, a 6-unit cell gave whole patches one flat tone and a mirror-like partition showed a smear
        const float3 albedo = reflection ? CacheAlbedo(surface) : 1;
        if (visible >= 0.6) {
            if (reflection) StoreRadiance(key, min(shown / albedo, 384.0), table);
            measured = shown;
            confidence = 1;
        } else {
            // Off screen the cache holds what the screen showed there when it was seen; the world's light fills what
            // it does not cover. Reflections once took the world's light alone with the lamps on: where the lamps are
            // not known (or voted dark) hits off screen came out black and the reflection changed with the view
            // The cell and its neighbour on each axis towards the hit, weighted by where the hit lies in the cell, so
            // the light runs smoothly across cells: the cell alone lit a floor off screen in flat 6-unit squares,
            // a staircase in a partition's reflection
            const float3 offset = cellPosition - cell;
            const float3 toward = abs(offset);
            float3 cached = 0;
            float found = 0;
            float3 value;
            const float centreWeight = (1 - toward.x) * (1 - toward.y) * (1 - toward.z);
            const float centreFresh = ReadRadiance(key, table, value) * centreWeight;
            if (centreFresh > 0) {
                cached += value * centreFresh;
                found += centreFresh;
            }
            [unroll]
            for (uint a = 0; a < 3; ++a) {
                int3 across = 0;
                across[a] = offset[a] >= 0 ? 1 : -1;
                const float w = centreWeight / max(1 - toward[a], 1e-3) * toward[a];
                const float fresh = w > 0.01 ? ReadRadiance(RadianceKey(cell + across, surface, -ray.Direction), table, value) * w : 0;
                if (fresh > 0) {
                    cached += value * fresh;
                    found += fresh;
                }
            }
            const float possible = centreWeight + dot(centreWeight / max(1 - toward, 1e-3), toward);
            float weight = 0;
            if (found > 0) {
                cached /= found;
                weight = saturate(found / max(possible, 1e-3) * 1.25);
            }
            weight *= 1 - visible;
            measured += cached * albedo * weight;
            confidence += weight;
        }
    }
    const float falloff = 1 - smoothstep(ray.TMax * 0.8, ray.TMax, hit);
    const float2 uv = surface.material.z ? SurfaceUv(surface) : 0;
    const float3 emitterColor = emissive ? SampleMaterial(emissive, 0, uv, true) : 0;
    const bool glowing = Luma(emitterColor) > 0.02;
    // One hit in sixteen: on screen it also rebuilds its light from the world, to match the two (WorldGain); off
    // screen it is counted, and counted black where even the matched light leaves it so
    const bool sampled = wantLampLight != 0 && (Hash(asuint(world.x) ^ Hash(asuint(world.y) ^ Hash(asuint(world.z) + frame))) & 15) == 0;
    if (sampled) {
        uint unused;
        const uint at = GainOffset + table * 64;
        lampState.InterlockedAdd(at + 44, 1, unused);
        if (visible >= 0.6) lampState.InterlockedAdd(at + 48, 1, unused);
        if (diffuse) lampState.InterlockedAdd(at + 52, 1, unused);
        if (dot(surface.normal, surface.normal) > 0.5) lampState.InterlockedAdd(at + 56, 1, unused);
        if (glowing) lampState.InterlockedAdd(at + 60, 1, unused);
    }
    if (sampled && visible >= 0.6 && diffuse && !glowing) {
        float3 albedo;
        const float3 rebuilt = RebuiltLight(surface, world, uv, reflection, -ray.Direction, albedo);
        AddGainSample(table, shown, rebuilt, albedo);
    }
    if (reflection && confidence >= 0.999) return measured;
    if (readAmbient && visible > 0) {
        // A coloured panel (vending machine, screen, sign) may be lit or drawn in additive passes after the ambient
        // copy, leaving beforeLamps near zero while shown is bright and saturated. Check shown itself, gated by the
        // hit's own diffuse albedo saturation when beforeLamps is dark so a coloured lamp on a grey wall adds no bonus.
        const float3 source = shown;
        const float lowest = min(source.r, min(source.g, source.b));
        const float peak = RadiancePeak(source);
        const float saturation = (peak - lowest) / max(peak, 1e-4);
        const float satLow = surface.level ? 0.45 : 0.28;
        const float satHigh = surface.level ? 0.72 : 0.58;
        float chroma = smoothstep(satLow, satHigh, saturation) * smoothstep(0.004, 0.025, peak);
        [branch] if (chroma > 0) {
            const float3 amb = min(beforeLamps, shown);
            const float ambPeak = RadiancePeak(amb);
            const float ambSat = (ambPeak - min(amb.r, min(amb.g, amb.b))) / max(ambPeak, 1e-4);
            const float fromAmbient = smoothstep(satLow, satHigh, ambSat) * smoothstep(0.004, 0.025, ambPeak);
            const float3 baseColor = SampleMaterial(diffuse, 0, uv, true);
            const float basePeak = RadiancePeak(baseColor);
            const float baseMin = min(baseColor.r, min(baseColor.g, baseColor.b));
            const float baseSat = (basePeak - baseMin) / max(basePeak, 1e-4);
            // Reject warm wood/leather/rust (R > G > B with G well above B) so lit wooden furniture does not glow.
            const float warmWood = baseColor.r > baseColor.g && baseColor.g > baseColor.b
                ? smoothstep(0.12, 0.30, (baseColor.g - baseColor.b) / max(baseColor.r - baseColor.b, 1e-4))
                : 0.0;
            chroma *= max(fromAmbient, smoothstep(0.38, 0.68, baseSat)) * (1.0 - warmWood);
            const float3 excess = max(source - lowest, 0);
            const float3 tint = min(pow(excess, 0.65) * 0.65, 0.90) * chroma;
            measured += tint * ((emissiveBoost - 1) * visible);
        }
    }
    if (confidence >= 0.999 && !emissive) return measured * falloff;
    const float emissionScale = reflection || !emissive ? 1 : EmissionGain(surface.fixture);
    const float3 emission = ExpandLinear(emitterColor) * emissionScale;
    const float3 observed = measured / max(confidence, 1e-4);
    float3 light = reflection ? measured : max(observed, emission) * confidence;
    if (confidence < 1) {
        float3 albedo;
        const float3 rebuilt = RebuiltLight(surface, world, uv, reflection, -ray.Direction, albedo) * WorldGain(table);
        if (sampled) {
            uint unused;
            lampState.InterlockedAdd(GainOffset + table * 64 + 32, 1, unused);
            if (Luma(rebuilt) < 0.002) lampState.InterlockedAdd(GainOffset + table * 64 + 36, 1, unused);
        }
        light += (min(rebuilt, 16.0) + emission) * (1 - confidence);
    }
    // Sample listed emitters explicitly. Keep the rest of the hit's radiance in the hemisphere estimator.
    if (!reflection && any(emission > 0)) {
        [loop]
        for (uint i = 0; i < emitterCount; ++i) {
            if (emitters[i].instance != surface.instance || emitters[i].primitive != surface.primitive) continue;
            light = max(0, light - emission);
            break;
        }
    }
    if (reflection && surface.fixture && wantLampLight != 0 && confidence < 1)
        light = max(light, FixtureGlow(world, surface.normal) * (1 - confidence));
    return reflection ? light : light * falloff;
}

float3 SampleEmitter(float3 origin, float3 normal, inout uint state)
{
    uint selected = 0;
    float total = 0, selectedWeight = 0;
    // The projected size is a selection heuristic. Every listed triangle retains a nonzero probability.
    [loop]
    for (uint i = 0; i < emitterCount; ++i) {
        const Emitter candidate = emitters[i];
        const float3 toward = candidate.origin + (candidate.edgeU + candidate.edgeV) / 3 - origin;
        const float squared = max(1, dot(toward, toward));
        const float facing = max(0.02, dot(normal, toward) * rsqrt(squared));
        const float weight = candidate.power * facing / (squared + 16 * 16);
        total += weight;
        if (Random(state) * total < weight) {
            selected = i;
            selectedWeight = weight;
        }
    }
    if (selectedWeight <= 0) return 0;
    const Emitter emitter = emitters[selected];
    const float u = sqrt(Random(state));
    const float v = Random(state);
    const float3 target = emitter.origin + emitter.edgeU * (u * (1 - v)) + emitter.edgeV * (u * v);
    const float3 offset = target - origin;
    const float distance = length(offset);
    if (distance <= 2 || distance >= bounceReach) return 0;
    const float3 direction = offset / distance;
    const float cosine = dot(normal, direction);
    if (cosine <= 0) return 0;

    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0;
    ray.TMax = distance + 1;
    HitSurface surface;
    const float hit = TraceNearest(ray, true, true, surface);
    if (hit < 0 || surface.instance != emitter.instance || surface.primitive != emitter.primitive) return 0;
    const uint texture = surface.material.z >> 16;
    if (!texture) return 0;
    const float3 emission = ExpandLinear(SampleMaterial(texture, 0, SurfaceUv(surface), true));
    const float3 areaNormal = cross(emitter.edgeU, emitter.edgeV) * 0.5;
    const float falloff = 1 - smoothstep(bounceReach * 0.8, bounceReach, distance);
    const float weight = cosine * abs(dot(areaNormal, direction)) * total /
        (3.14159265 * distance * distance * selectedWeight);
    return emission * (min(weight, 8) * falloff * EmissionGain(surface.fixture));
}

float3 StoredNormal(int2 pixel, out bool written)
{
    pixel = clamp(pixel, int2(0, 0), int2(renderSize) - 1);
    const float4 encoded = reflectionNormals[pixel];
    written = encoded.a > 0.5;
    float3 value = encoded.bgr;
    if (reflectionNormalMode == 2) value = DecodeSrgb(value);
    return normalize(value * 2 - 1);
}

// The normal map's normal averaged over 5x5 pixels of the same surface (nine taps two pixels apart, those within 45
// degrees of the centre's). Per pixel, a brushed partition's normal map sent each pixel's ray its own way, and FSR's
// shift gave a pixel another texel of it every frame: the reflection shimmered, and FSR's averaging turned that into
// a smear softer than the history it came from. Relief larger than the window stays
float3 ReflectionNormal(int2 pixel, float3 geometric)
{
    [branch] if (reflectionNormalMode == 0 || (skip & SkipReflectionNormal)) return geometric;
    bool written;
    const float3 centre = StoredNormal(pixel, written);
    if (!written) return 0;
    float3 sum = centre;
    [unroll]
    for (int i = 0; i < 9; ++i) {
        if (i == 4) continue;
        bool tapWritten;
        const float3 tap = StoredNormal(pixel + int2(i % 3 - 1, i / 3 - 1) * 2, tapWritten);
        if (tapWritten && dot(tap, centre) > 0.7) sum += tap;
    }
    const float3 shading = normalize(sum);
    return dot(shading, geometric) > 0.15 ? shading : geometric;
}

// Interleaved gradient noise (Jimenez 2014), moved along each frame: neighbouring texels get evenly spread values, so
// the rays' error is fine grained instead of the clumps white noise gives, which the filters remove far better
float GradientNoise(float2 pixel, uint offset)
{
    pixel += 5.588238 * float(offset & 63u);
    return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

// R2 sequence with a per-texel rotation.
float2 Sequence(uint index, float2 rotation)
{
    return frac(rotation + float(index & 0xffffu) * float2(0.7548776662, 0.5698402910));
}

float2 PackNormal(float3 normal)
{
    normal /= max(1e-4, dot(abs(normal), 1));
    return normal.z >= 0 ? normal.xy : (1 - abs(normal.yx)) * (step(0, normal.xy) * 2 - 1);
}

float3 UnpackNormal(float2 encoded)
{
    float3 normal = float3(encoded, 1 - dot(abs(encoded), 1));
    normal.xy += saturate(-normal.z) * (1 - step(0, normal.xy) * 2);
    return normalize(normal);
}

float3 SurfaceEdge(float3 a, bool validA, float3 b, bool validB)
{
    const float lengthA = dot(a, a), lengthB = dot(b, b);
    validA = validA && lengthA > 1e-8;
    validB = validB && lengthB > 1e-8;
    if (validA && (!validB || lengthA < lengthB)) return a;
    return validB ? b : 0;
}

void ClearTrace(uint2 coord)
{
    if (wantOcclusion || wantBounce || view == 3) {
        raw[coord] = view == 3 ? 1000 : 1;
        bounceRaw[coord] = 0;
    }
    if (wantReflection != 0) {
        reflectionRaw[coord] = 0;
        reflectionGuide[coord] = 0;
    }
}

// Analytical ray-sphere compositing for smoke, dust, sparks and muzzle flashes along a reflection ray.
float3 CompositeReflectionParticles(RayDesc ray, float maxT, float3 background)
{
    if (particleCount == 0) return background;
    float4 layers[4] = {(float4)0, (float4)0, (float4)0, (float4)0};
    float3 emission[4] = {(float3)0, (float3)0, (float3)0, (float3)0};
    [loop]
    for (uint i = 0; i < particleCount; ++i) {
        const Particle p = particles[i];
        const float3 oc = ray.Origin - p.position;
        const float b = dot(oc, ray.Direction);
        if (b > p.radius || -b - p.radius > maxT) continue;
        const float tClosest = clamp(-b, 0.0, maxT);
        // Avoid painting a reflecting surface itself when it sits inside a particle sphere.
        const float nearFade = smoothstep(4.0, 28.0, tClosest);
        if (nearFade <= 0.001) continue;
        const float3 closest = oc + ray.Direction * tClosest;
        const float distSq = dot(closest, closest);
        const float r2 = p.radius * p.radius;
        if (distSq >= r2) continue;
        const float soft = 1 - distSq / r2;
        const float profile = soft * soft * nearFade;
        uint layer = min(3u, uint(sqrt(tClosest / max(maxT, 1)) * 4));
        if (p.alpha > 0) {
            // Smoke/dust vertex colours are near white while their sprite texture is dark wispy grey;
            // keep them in natural linear room range instead of ExpandLinear HDR blow-out.
            const float op = saturate(p.alpha * profile * 0.45);
            float optical = -log(max(1 - op, 0.001));
            layers[layer] += float4(p.color * 0.16, 1) * optical;
        } else {
            emission[layer] += (p.color * 1.2) * (-p.alpha * profile * 0.60);
        }
    }
    [unroll] for (int l = 3; l >= 0; --l) {
        float opacity = 1 - exp(-layers[l].a);
        background = lerp(background, layers[l].rgb / max(layers[l].a, 0.001), opacity) + emission[l] * (1 - 0.5 * opacity);
    }
    return background;
}

#include "rt_probes.hlsli"
#include "rt_atmosphere.hlsli"

// Classify 8x8 tiles before reconstructing normals. Matte tiles retain the sparse
// observations used for radiance and for deciding whether a lamp was switched off.
groupshared uint tileReflects;

[numthreads(8, 8, 1)]
void Trace(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    bool inside = all(id.xy < traceSize);
    const int2 pixel = PixelOf(id.xy);
    const bool anchor = ReflectionAnchor(id.xy);
    const uint2 cell = FullReflectionGrid() ? id.xy >> 1 : id.xy;
    const bool observeRadiance = (wantReflection || wantBounce) && (colorInputs & 1u) && anchor &&
        (((cell.x & 1) | ((cell.y & 1) << 1)) == (frame & 3));
    const bool countLamps = wantLampLight != 0 && lightCount != 0 && anchor && ((cell.x + cell.y * 3 + frame) & 3) == 0;
    bool matte = false;
    if (wantReflection && reflectionNormalMode) {
        if (lane == 0) tileReflects = 0;
        GroupMemoryBarrierWithGroupSync();
        bool candidate = false;
        if (inside) {
            float4 spec = reflectionSpecular[pixel];
            float3 level = reflectionNormalMode == 2 ? DecodeSrgb(spec.rgb) : spec.rgb;
            candidate = max(level.x, max(level.y, level.z)) >= 0.02 && MaterialRoughness(level, spec.a) < ReflectionFadeEnd;
        }
        if (candidate) InterlockedOr(tileReflects, 1u);
        GroupMemoryBarrierWithGroupSync();
        matte = tileReflects == 0;
    }
    if (!inside) return;
    if (wantReflection) reflectionMotion[id.xy] = 0;
    if (matte && !observeRadiance && !countLamps) {
        ClearTrace(id.xy);
        return;
    }
    bool valid;
    const float3 position = WorldAt(pixel, valid);
    if (!valid || ReflectionSkipped(id.xy, pixel) || ReflectionCheckerSkipped(id.xy, pixel)) {
        ClearTrace(id.xy);
        return;
    }
    // The normal from the nearer neighbour on each axis, so edges take the surface the pixel is on
    bool rightValid, leftValid, downValid, upValid;
    const float3 right = WorldAt(pixel + int2(1, 0), rightValid) - position;
    const float3 left = position - WorldAt(pixel - int2(1, 0), leftValid);
    const float3 down = WorldAt(pixel + int2(0, 1), downValid) - position;
    const float3 up = position - WorldAt(pixel - int2(0, 1), upValid);
    const float3 dx = SurfaceEdge(right, rightValid, left, leftValid);
    const float3 dy = SurfaceEdge(down, downValid, up, upValid);
    float3 normal = cross(dy, dx);
    const float normalSquared = dot(normal, normal);
    if (view != 3 && (!isfinite(normalSquared) || normalSquared <= 1e-12)) {
        ClearTrace(id.xy);
        return;
    }
    normal *= rsqrt(max(normalSquared, 1e-12));
    const float3 eye = Eye();
    if (dot(normal, eye - position) < 0) normal = -normal;

    // The view ray's first hit in the traced scene. The depth puts surfaces about 0.5 % of the distance behind where
    // the scene has them (view 3 measures it), enough for rays started from the depth to begin behind the very surface
    // they leave. Where the scene has the pixel's surface the rays start on its hit; from the depth only where the scene
    // lacks it (characters out of the scene, the weapon in hand).
    const float distance = length(position - eye);
    const float3 forward = (position - eye) / distance;
    const float viewDepth = dot(worldToClip[3], float4(position, 1));
    // Whether the receiver reflects, before the view ray: on the reflections' full grid most texels are walls and floors
    // that do not, and a texel with nothing else to do (no occlusion or bounce in this call, no observation, no lamp
    // count) leaves without tracing it
    float3 shading = 0, specColor = 0;
    float specGloss = 1;
    bool reflective = false;
    if (wantReflection != 0 && !matte) {
        shading = ReflectionNormal(pixel, normal);
        float4 spec = 1;
        [branch] if (reflectionNormalMode) spec = reflectionSpecular[pixel];
        specColor = reflectionNormalMode == 2 ? DecodeSrgb(spec.rgb) : spec.rgb;
        specGloss = spec.a;
        // Past ReflectionFadeEnd the composite shows none of it
        reflective = viewDepth > 0 && viewDepth <= 65504 && dot(shading, shading) > 0.5 && dot(-forward, shading) > 0 &&
            max(specColor.r, max(specColor.g, specColor.b)) >= 0.02 &&
            (reflectionNormalMode == 0 || MaterialRoughness(specColor, specGloss) < ReflectionFadeEnd);
    }
    if (view != 3 && wantOcclusion == 0 && wantBounce == 0 && !reflective && !observeRadiance && !countLamps) {
        ClearTrace(id.xy);
        return;
    }
    HitSurface primary;
    float hit;
    {
        // The ray starts just short of the depth's surface, not at the eye: only a hit within max(4, 3 %) of the depth
        // counts as the pixel's surface, and a ray across the whole room to find it cost most of the view ray. View 3
        // measures the scene against the depth over the whole way
        const float start = view == 3 ? 0 : max(0, distance - max(8.0, 0.06 * distance));
        RayDesc ray;
        ray.Origin = eye + forward * start;
        ray.Direction = forward;
        ray.TMin = 0;
        ray.TMax = distance * 1.05 + 50 - start;
        primary = (HitSurface)0;
        hit = -1;
        // The reflections' observation needs the surface's material: its table keeps light over albedo
        if (!(skip & SkipViewRay) || view == 3)
            hit = TraceNearest(ray, observeRadiance, observeRadiance && wantReflection != 0, primary);
        if (hit >= 0) hit += start;
    }
    if (view == 3) {
        // The hit's offset from the depth, a share of the distance (negative: the scene is nearer); 1000 no hit
        raw[id.xy] = hit >= 0 ? (hit - distance) / distance : 1000;
        return;
    }
    const bool onScene = hit >= 0 && abs(hit - distance) < max(4.0, 0.03 * distance);
    const float3 surface = onScene ? eye + forward * hit : position;
    if (observeRadiance && (primary.level || primary.prop) && abs(hit - distance) <= max(2, 0.01 * distance)) {
        if (wantBounce) StoreRadiance(RadianceKey(int3(round(surface / 6.0)), primary, normal), SceneLight(pixel, false), 0);
        // Over the albedo as the reflection hits store it (479ac81): stored as the colour, a cell last seen directly read
        // back times the albedo again, three to five times too dark, and a room off screen came out blotched (cells a
        // reflection had stored beside cells seen directly), then dark
        if (wantReflection) StoreRadiance(RadianceKey(int3(round(surface / 2.0)), primary, normal),
            min(SceneLight(pixel, true) / CacheAlbedo(primary), 384.0), 1);
    }

    const float3 tangentSeed = abs(normal.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0);
    const float3 tangent = normalize(cross(tangentSeed, normal));
    const float3 bitangent = cross(normal, tangent);
    const float3 origin = surface + normal * (onScene ? bias : bias + 0.01 * distance);

    if (countLamps && !(skip & SkipLampCount)) CountLampReceivers(surface, normal);

    uint rotationState = Hash(id.x * 1973 + id.y * 9277 + 1);
    if (wantReflection != 0) {
        reflectionRaw[id.xy] = 0;
        reflectionGuide[id.xy] = 0;
        if (reflective) {
            const float rough = reflectionNormalMode ? MaterialRoughness(specColor, specGloss) : 0;
            // Match the SSR ray at the seam. Roughness changes the hit footprint and receiver filter.
            RayDesc ray;
            ray.Origin = origin;
            ray.Direction = reflect(forward, shading);
            ray.TMin = 2;
            ray.TMax = 4000; // as the screen reflection's ray (1200 left a room's far wall out)
            float hit = -1;
            float3 reflection = 0;
            const float cosine = dot(ray.Direction, shading);
            // No masking term: the composite's Fresnel and roughness fade already stand for it, as they do for SSR
            // The hit's light over a third of the lobe's width (LightAt keeps at least a pixel either way): the full width
            // smeared the floor next to the sharp screen reflection, none left each half-size texel's hit snapping between
            // screen pixels with FSR's shift, a noise the history took long to settle
            if (cosine > 0 && dot(ray.Direction, normal) > 0 && !(skip & SkipReflectionRay)) {
                float remaining = 1;
                [loop] for (uint layer = 0; layer < 3; ++layer) {
                    float3 displacement;
                    float distanceHit, opacity;
                    float3 sampleLight = HitRadiance(ray, eye, true, rough * rough * 0.07 * 0.3,
                        distanceHit, displacement, opacity);
                    if ((effects & 64) && distanceHit < 0) {
                        sampleLight = CloudMiss(ray.Direction);
                        if (RadiancePeak(sampleLight) > 0.0001) distanceHit = ray.TMax;
                    }
                    if (effects & 32) sampleLight += LampCores(ray, distanceHit);
                    if (!layer) {
                        hit = distanceHit;
                        reflectionMotion[id.xy] = float4(reflect(displacement, shading), 0);
                    }
                    if (layer == 2 || distanceHit < 0 || distanceHit + 0.25 >= ray.TMax) opacity = 1;
                    reflection += sampleLight * (opacity * remaining);
                    remaining *= 1 - opacity;
                    if (remaining < 0.02) break;
                    ray.TMin = distanceHit + 0.25;
                }
                if (particleCount > 0) {
                    const float maxT = hit > 0 ? hit : ray.TMax;
                    reflection = CompositeReflectionParticles(ray, maxT, reflection);
                    if (hit < 0 && RadiancePeak(reflection) > 0.005) hit = 200;
                }
            }
            reflectionRaw[id.xy] = float4(reflection, viewDepth);
            reflectionGuide[id.xy] = float4(PackNormal(shading), hit, rough);
        }
    }
    if (wantOcclusion == 0 && wantBounce == 0) return;
    const uint hemisphereRays = bounceRays > 1 && emitterCount > 0 ? bounceRays - 1 : bounceRays;
    // The bounce's hemisphere rays are drawn as the occlusion's are (cosine-weighted, from the same origin, as far or
    // further) and their nearest hits count towards the occlusion: of its 8 rays only the rest are traced (8 rays took
    // some 2.4 of the helper's 15 ms)
    const bool sharedRays = rays != 0 && wantBounce != 0 && hemisphereRays != 0 && bounceReach >= reach;
    const uint occlusionRays = (skip & SkipOcclusionRays) ? 0u : sharedRays ? rays - min(rays, hemisphereRays) : rays;
    float occluded = 0;
    const float2 occlusionRotation = float2(GradientNoise(float2(id.xy), frame), GradientNoise(float2(id.yx) + 37, frame + 17));
    for (uint i = 0; i < occlusionRays; ++i) {
        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = Hemisphere(normal, tangent, bitangent, Sequence(frame * occlusionRays + i, occlusionRotation));
        ray.TMin = 0;
        ray.TMax = reach;
        const float t = TraceAny(ray);
        if (t >= 0) occluded += 1 - t / reach;
    }

    float3 bounce = 0;
    if (wantBounce != 0) {
        const float2 bounceRotation = float2(GradientNoise(float2(id.xy) + 71, frame + 29), GradientNoise(float2(id.yx) + 113, frame + 43));
        for (uint i = 0; i < ((skip & SkipBounceRays) ? 0u : hemisphereRays); ++i) {
            RayDesc ray;
            ray.Origin = origin;
            ray.Direction = Hemisphere(normal, tangent, bitangent, Sequence(frame * hemisphereRays + i, bounceRotation));
            ray.TMin = 0;
            ray.TMax = bounceReach;
            float distanceHit;
            // A quarter of the hemisphere's width a ray at the hit, narrower with more rays
            float unusedOpacity;
            float3 unusedMotion;
            bounce += HitRadiance(ray, eye, false, 0.5 * rsqrt(float(max(hemisphereRays, 1u))), distanceHit, unusedMotion, unusedOpacity);
            if (sharedRays && distanceHit >= 0 && distanceHit < reach) occluded += 1 - distanceHit / reach;
        }
        bounce /= max(hemisphereRays, 1u);
        if (emitterCount > 0 && bounceRays > 0 && !(skip & SkipEmitter)) {
            uint emitterState = Hash(rotationState + frame * 26699);
            bounce += SampleEmitter(origin, normal, emitterState);
        }
    }
    raw[id.xy] = 1 - occluded / max(occlusionRays + (sharedRays ? hemisphereRays : 0u), 1u);
    if ((effects & 4) && wantBounce && !view && historyValid) bounce = ProbeLight(position, normal, bounce);
    bounceRaw[id.xy] = float4(bounce, min(viewDepth, 65504));
}

// The reflection of a rough receiver's texel off its block's anchor (ReflectionSkipped): bilinear from the anchors of
// the blocks around it on the same receiver (view depth, roughness). Trace has written every anchor and this writes
// none, so the reads and writes never meet. The hit decides by weight: a texel between a hit and a miss takes the
// side with more weight, as the history then treats it (a miss lowers the coverage, not the colour)
// A checkerboard texel (ReflectionCheckerSkipped) from its four neighbours on the same receiver, which Trace wrote this
// frame; a neighbour that is itself filled (a rough texel off its anchor, in this same dispatch) is passed over
void FillCheckerTexel(uint2 texel, int2 pixel)
{
    bool valid;
    const float3 position = WorldAt(pixel, valid);
    if (!valid) return; // Trace cleared it
    const float viewDepth = dot(worldToClip[3], float4(position, 1));
    if (viewDepth <= 0 || viewDepth > 65504) return;
    const float rough = ReceiverRoughness(pixel);
    const float tolerance = max(3, 0.015 * viewDepth);
    float3 sum = 0;
    float total = 0, hitSum = 0, hitWeight = 0;
    float2 normal = 0;
    [unroll]
    for (int i = 0; i < 4; ++i) {
        const int2 offset = i < 2 ? int2(i * 2 - 1, 0) : int2(0, i * 2 - 5);
        const int2 tap = int2(texel) + offset;
        if (any(tap < 0) || any(tap >= int2(traceSize))) continue;
        if (ReflectionSkipped(uint2(tap), PixelOf(uint2(tap)))) continue;
        const float4 value = reflectionRaw[tap];
        const float4 guide = reflectionGuide[tap];
        if (value.a <= 0 || abs(value.a - viewDepth) > tolerance || abs(guide.w - rough) > 0.12 || !all(isfinite(value))) continue;
        if (total == 0) { normal = guide.xy; reflectionMotion[texel] = reflectionMotion[tap]; }
        total += 1;
        if (guide.z > 0) {
            sum += value.rgb;
            hitSum += guide.z;
            hitWeight += 1;
        }
    }
    if (total <= 0) return;
    const bool hit = hitWeight * 2 >= total;
    reflectionRaw[texel] = float4(hit ? sum / hitWeight : 0, viewDepth);
    reflectionGuide[texel] = float4(normal, hit ? hitSum / hitWeight : -1, rough);
}

[numthreads(8, 8, 1)]
void FillReflection(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize)) return;
    const int2 pixel = PixelOf(id.xy);
    if (ReflectionCheckerSkipped(id.xy, pixel)) {
        FillCheckerTexel(id.xy, pixel);
        return;
    }
    if (!ReflectionSkipped(id.xy, pixel)) return;
    bool valid;
    const float3 position = WorldAt(pixel, valid);
    if (!valid) return; // Trace cleared it
    const float viewDepth = dot(worldToClip[3], float4(position, 1));
    if (viewDepth <= 0 || viewDepth > 65504) return;
    const float rough = ReceiverRoughness(pixel);
    const float tolerance = max(3, 0.015 * viewDepth);
    const int2 base = int2(id.xy) & ~1;
    const float2 f = float2(int2(id.xy) - base) * 0.5;
    float3 sum = 0;
    float total = 0, hitSum = 0, hitWeight = 0, best = 0;
    float2 normal = 0;
    [unroll]
    for (int i = 0; i < 4; ++i) {
        const int2 corner = int2(i & 1, i >> 1);
        const int2 tap = base + corner * 2;
        const float2 weights = lerp(1 - f, f, float2(corner));
        const float weight = weights.x * weights.y;
        if (weight <= 0 || any(tap >= int2(traceSize))) continue;
        const float4 value = reflectionRaw[tap];
        const float4 guide = reflectionGuide[tap];
        if (value.a <= 0 || abs(value.a - viewDepth) > tolerance || abs(guide.w - rough) > 0.12 || !all(isfinite(value))) continue;
        total += weight;
        if (weight > best) {
            best = weight;
            reflectionMotion[id.xy] = reflectionMotion[tap];
            normal = guide.xy;
        }
        if (guide.z > 0) {
            sum += value.rgb * weight;
            hitSum += guide.z * weight;
            hitWeight += weight;
        }
    }
    if (total <= 0) return;
    const bool hit = hitWeight * 2 >= total;
    reflectionRaw[id.xy] = float4(hit ? sum / hitWeight : 0, viewDepth);
    reflectionGuide[id.xy] = float4(normal, hit ? hitSum / hitWeight : -1, rough);
}

float3 CubeDirection(uint face, float2 uv)
{
    if (face == 0) return float3(1, -uv.y, -uv.x);
    if (face == 1) return float3(-1, -uv.y, uv.x);
    if (face == 2) return float3(uv.x, 1, uv.y);
    if (face == 3) return float3(uv.x, -1, -uv.y);
    if (face == 4) return float3(uv.x, -uv.y, 1);
    return float3(-uv.x, -uv.y, -1);
}

// The lamp shadow atlas in blocks of 8x8 texels (one ShadowMaps group), per lamp: the frame (plus one) in which a
// visible surface in the lamp's reach looked along a direction in the block or one around it. ShadowMaps traces only
// those: tracing every texel of four lamps' cubes (25 million rays) took 7.4 ms of a 14.5 ms frame on a 7600 XT.
// After the registry slots and the world light sums in lampState (rt_server.hpp ShadowMaskOffset)
static const uint ShadowMaskOffset = GainReport + 128;

uint ShadowBlock(uint2 block)
{
    return block.y * (3 * shadowFaceSize / 8) + block.x;
}

[numthreads(8, 8, 1)]
void MarkShadows(uint3 id : SV_DispatchThreadID)
{
    // On the reflections' full grid the anchors alone, as many pixels as at half size
    if (any(id.xy >= traceSize) || !ReflectionAnchor(id.xy)) return;
    bool valid;
    const float3 world = WorldAt(PixelOf(id.xy), valid);
    if (!valid) return;
    // The arms and weapon in hand get no traced lamp shadow (contact_shadows.hlsl LampVisibility, within 64 units)
    if (length(world - Eye()) < 64) return;
    const int blocksPerFace = int(shadowFaceSize / 8);
    [loop]
    for (uint i = 0; i < shadowLightCount; ++i) {
        const PointLight light = lights[i];
        const float3 offset = world - light.position;
        const float distance = length(offset);
        if (distance < 1 || distance * light.inverseRadius >= 1) continue;
        uint face;
        float2 uv;
        CubeCoordinates(offset, face, uv);
        const int2 block = clamp(int2(uv * blocksPerFace), 0, blocksPerFace - 1);
        const int2 tile = int2(face % 3, face / 3) * blocksPerFace;
        // A half-size pixel stands for four, and the game filters the shadow: the blocks around too, within the face
        [unroll]
        for (int y = -1; y <= 1; ++y) {
            [unroll]
            for (int x = -1; x <= 1; ++x) {
                const int2 around = block + int2(x, y);
                if (any(around < 0) || any(around >= blocksPerFace)) continue;
                lampState.Store(ShadowMaskOffset + (ShadowBlock(uint2(tile + around)) * 4 + i) * 4, frame + 1);
            }
        }
    }
}

[numthreads(8, 8, 1)]
void ShadowMaps(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(3, 2) * shadowFaceSize)) return;
    const uint2 tile = id.xy / shadowFaceSize;
    const float2 uv = (float2(id.xy % shadowFaceSize) + 0.5) * (2.0 / shadowFaceSize) - 1;
    const float3 direction = normalize(CubeDirection(tile.x + 3 * tile.y, uv));
    // Where this frame's screen does not look the last trace stays (a lamp's channel may hold another lamp's there,
    // but nothing reads it this frame)
    float4 radialDepth = gameLampShadows[id.xy];
    const uint block = ShadowBlock(id.xy / 8);
    [loop]
    for (uint i = 0; i < 4; ++i) {
        if (i >= shadowLightCount) {
            radialDepth[i] = 1;
            continue;
        }
        if (lampState.Load(ShadowMaskOffset + (block * 4 + i) * 4) != frame + 1) continue;
        radialDepth[i] = 1;
        const PointLight light = lights[i];
        RayDesc ray;
        ray.Origin = light.position;
        ray.Direction = direction;
        ray.TMin = 20;
        ray.TMax = rcp(light.inverseRadius);
        if (ray.TMax <= ray.TMin) continue;
        const float t = TraceLampDepth(ray, i);
        if (t >= 0) radialDepth[i] = saturate(t * light.inverseRadius);
    }
    gameLampShadows[id.xy] = radialDepth;
}

float4 ReadHistory(int2 texel)
{
    texel = clamp(texel, int2(0, 0), int2(traceSize) - 1);
    return parity == 0 ? historyA[texel] : historyB[texel];
}

float3 ReadBounce(int2 texel)
{
    texel = clamp(texel, int2(0, 0), int2(traceSize) - 1);
    return (parity == 0 ? bounceA[texel] : bounceB[texel]).rgb;
}

float3 LimitRadiance(float3 color, float limit)
{
    if (!all(isfinite(color))) return 0;
    return color * min(1, limit / max(RadiancePeak(color), 1e-4));
}

// This frame's rays around a texel on the same receiver (depth, and for reflections normal, roughness and a hit):
// how bright the texel itself may be, and the mean and spread for keeping the history in range
struct Neighbourhood
{
    float limit;    // relative: a lone sample far above every neighbour is cut, in a dark room as much as in a lit one
    float3 mean;    // with the texel itself, already limited
    float3 sigma;
    uint count;     // neighbours that passed (without the texel)
};

Neighbourhood GatherNeighbourhood(uint2 coord, float distance, bool reflection, float4 guide, float3 centre, bool fresh)
{
    const float tolerance = max(3, 0.015 * distance);
    const float3 normal = reflection ? UnpackNormal(guide.xy) : 0;
    float brightest = 0, second = 0;
    float3 brightestColor = 0;
    float3 sum = 0, squares = 0;
    uint neighbours = 0;
    [unroll]
    for (int i = 0; i < 9; ++i) {
        if (i == 4) continue;
        const int2 tap = int2(coord) + int2(i % 3 - 1, i / 3 - 1);
        if (any(tap < 0) || any(tap >= int2(traceSize))) continue;
        const float4 value = reflection ? reflectionRaw[tap] : bounceRaw[tap];
        if (value.a <= 0 || abs(value.a - distance) > tolerance || !all(isfinite(value))) continue;
        if (reflection) {
            const float4 neighbourGuide = reflectionGuide[tap];
            // A miss carries no radiance: counted as a dark neighbour it would cut a real highlight
            if (neighbourGuide.z <= 0) continue;
            if (abs(neighbourGuide.w - guide.w) > 0.12 || dot(normal, UnpackNormal(neighbourGuide.xy)) < 0.94) continue;
        }
        ++neighbours;
        const float peak = RadiancePeak(value.rgb);
        float3 contribution = value.rgb;
        if (!reflection && peak >= brightest) {
            // Fold the brightest neighbour in last, after its limit is known. A lone
            // hot ray must not seed all eight surrounding pixels when history resets.
            contribution = brightestColor;
            brightestColor = value.rgb;
        }
        second = max(second, min(brightest, peak));
        brightest = max(brightest, peak);
        sum += contribution;
        squares += contribution * contribution;
    }
    Neighbourhood result;
    result.count = neighbours;
    // Without history (a place just come into view, the dots of a quick turn) the texel may not pass the second
    // brightest neighbour; with it, twice that or the brightest, which keeps edges and real small highlights
    result.limit = neighbours >= 3 ? max(1e-3, fresh ? second : max(brightest, 2 * second)) : 32;
    if (!reflection) {
        if (fresh && neighbours > 0 && neighbours < 3) result.limit = max(1e-3, brightest);
        const float3 supported = neighbours >= 3 ? LimitRadiance(brightestColor, max(1e-3, max(second, RadiancePeak(centre)))) : brightestColor;
        sum += supported;
        squares += supported * supported;
    }
    const float3 limited = LimitRadiance(centre, result.limit);
    sum += limited;
    squares += limited * limited;
    result.mean = sum / (neighbours + 1);
    result.sigma = sqrt(max(0, squares / (neighbours + 1) - result.mean * result.mean));
    return result;
}

void ResolveReflection(uint2 coord, float3 position)
{
    const float4 current = reflectionRaw[coord];
    const float4 guide = reflectionGuide[coord];
    float4 color = 0, geometry = 0;
    if (current.a > 0) {
        float3 previousColor = 0;
        float blend = 1;
        color.a = guide.z > 0 ? 1 : 0;
        geometry = float4(guide.xy, current.a, guide.z);
        // A near-mirror's reflection moves with the reflected object's mirror image, behind the surface along the view
        // ray by the hit distance, not with the surface: follow that image into the last frame so that turning the
        // camera keeps the history instead of smearing or dropping it. Rougher lobes blur the image: the surface.
        const bool virtualImage = guide.z > 0 && guide.w < 0.2;
        const float3 delta = reflectionMotion[coord].xyz;
        const float3 followed = virtualImage ? position + normalize(position - Eye()) * guide.z + delta : position;
        float total = 0;
        if (reflectionHistoryValid) {
            const float4 previous = mul(previousWorldToClip, float4(followed, 1));
            if (previous.w > 0) {
                const float2 ndc = previous.xy / previous.w;
                const float2 pixel = (ndc * float2(0.5, -0.5) + 0.5) * renderSize + previousJitter;
                const float2 texel = pixel * traceSize / renderSize;
                const int2 base = int2(floor(texel));
                const float2 f = frac(texel);
                const float3 normal = UnpackNormal(guide.xy);
                float4 history = 0;
                float hitTotal = 0, hitWeight = 0;
                [unroll]
                for (int i = 0; i < 4; ++i) {
                    const int2 corner = int2(i & 1, i >> 1);
                    const int2 tap = base + corner;
                    if (any(tap < 0) || any(tap >= int2(traceSize))) continue;
                    const float4 old = parity == 0 ? reflectionGeometryA[tap] : reflectionGeometryB[tap];
                    // The image's own depth is not the receiver's there: then the normal and the hit distance decide
                    if (old.z <= 0 || (!virtualImage && abs(old.z - previous.w) > max(3, previous.w * 0.015)) ||
                        dot(normal, UnpackNormal(old.xy)) < 0.96) continue;
                    // Only a near-mirror's hit distance tells its reflected object apart; a glossy lobe's rays land at
                    // different distances every frame, and dropping the history on that showed raw single rays
                    const bool currentHit = guide.z > 0, oldHit = old.w > 0;
                    if (guide.w < 0.2) {
                        if (currentHit && oldHit) {
                            if (abs(guide.z - old.w) > max(6, min(guide.z, old.w) * 0.06) + length(delta)) continue;
                        } else if (currentHit != oldHit) continue;
                    }
                    const float4 oldColor = parity == 0 ? reflectionHistoryA[tap] : reflectionHistoryB[tap];
                    const float2 weights = lerp(1 - f, f, float2(corner));
                    const float weight = weights.x * weights.y;
                    history += oldColor * weight;
                    total += weight;
                    if (oldHit) {
                        hitTotal += old.w * weight;
                        hitWeight += weight;
                    }
                }
                if (total > 0.2) {
                    // 0.6 to 0.4 of this frame: at 0.5 to 0.25 a rough partition's reflection took about eight frames to
                    // settle from noise after a turn; with the rays' normal averaged (ReflectionNormal) it shimmers
                    // little, and the history has little to hide
                    blend = lerp(0.6, 0.4, saturate(guide.w * 2));
                    // A checkerboard texel's reflection this frame is its neighbours': half the weight, its own ray of
                    // the last frame stays in the history
                    if (ReflectionCheckerSkipped(coord, PixelOf(coord))) blend *= 0.5;
                    history /= total;
                    previousColor = history.rgb;
                    color.a = lerp(history.a, color.a, blend);
                    if (hitWeight > 0 && color.a > 0.08) {
                        const float oldHit = hitTotal / hitWeight;
                        geometry.w = guide.z > 0 ? lerp(oldHit, guide.z, blend) : oldHit;
                    }
                }
            }
        }
        const bool fresh = blend >= 1;
        const Neighbourhood around = GatherNeighbourhood(coord, current.a, true, guide, current.rgb, fresh);
        // A near-mirror can show a lamp's glint on a single texel: limited only where it has no history yet
        const float limit = guide.w < 0.16 && !fresh ? 32 : around.limit;
        // The history kept within the spread of this frame's rays around it (wider on rougher, noisier lobes), so that
        // what moved or went dark does not linger
        if (!fresh && around.count >= 3) {
            const float3 reach = around.sigma * lerp(1.25, 2.0, saturate(guide.w * 2)) + 0.002;
            previousColor = clamp(previousColor, around.mean - reach, around.mean + reach);
        }
        // A miss (nothing within reach) only lowers the coverage: blended in as black it dimmed the reflection
        color.rgb = guide.z > 0 || fresh ? lerp(previousColor, LimitRadiance(current.rgb, limit), blend) : previousColor;
    }
    if (parity == 0) {
        reflectionHistoryB[coord] = color;
        reflectionGeometryB[coord] = geometry;
    } else {
        reflectionHistoryA[coord] = color;
        reflectionGeometryA[coord] = geometry;
    }
}

// The resolved reflection into the game's copy, blurred within the same receiver (depth, normal, roughness) the wider
// the rougher; .a the receiver's view depth, 0 where there is none.
void FilterReflection(uint2 coord)
{
    const float4 centre = parity == 0 ? reflectionHistoryB[coord] : reflectionHistoryA[coord];
    const float depthC = reflectionRaw[coord].a;
    if (depthC <= 0 || centre.a <= 0.08) {
        gameReflection[coord] = 0;
        return;
    }
    const float4 guide = reflectionGuide[coord];
    const float3 normal = UnpackNormal(guide.xy);
    // texels; the hits themselves are already averaged over the lobe, as SSR's are. Wider and from roughness 0.1 it
    // blurred a second time: a brushed partition's reflection of chairs came out a smear next to the raw trace
    const float spread = 0.5 + 0.75 * guide.w;
    const float tolerance = max(3, 0.015 * depthC);
    float3 sum = centre.rgb;
    float weight = 1;
    const float change = length(centre.rgb - reflectionRaw[coord].rgb);
    [branch] if (guide.w >= 0.25 && (pressure < 0.3 || change > 0.025 || centre.a < 0.9)) {
        [unroll] for (int y = -2; y <= 2; ++y) {
            [unroll] for (int x = -2; x <= 2; ++x) {
                if (x == 0 && y == 0) continue;
                const int2 tap = int2(coord) + int2(x, y);
                if (any(tap < 0) || any(tap >= int2(traceSize))) continue;
                const float4 value = parity == 0 ? reflectionHistoryB[tap] : reflectionHistoryA[tap];
                const float depthT = reflectionRaw[tap].a;
                if (value.a <= 0.08 || depthT <= 0 || abs(depthT - depthC) > tolerance) continue;
                const float4 other = reflectionGuide[tap];
                if (abs(other.w - guide.w) > 0.12 || dot(normal, UnpackNormal(other.xy)) < 0.9) continue;
                const float w = exp(-(x * x + y * y) / (2 * spread * spread));
                sum += value.rgb * w;
                weight += w;
            }
        }
    }
    gameReflection[coord] = float4(sum / weight, depthC);
}

[numthreads(8, 8, 1)]
void Temporal(uint3 id : SV_DispatchThreadID)
{
    // Trace has finished with the lamp states and gains of this frame
    if (wantLampLight != 0 && id.y == 0 && id.x < lightCount) UpdateLampState(id.x);
    if (all(id.xy == 0)) UpdateGains();
    if (any(id.xy >= traceSize)) return;
    bool valid;
    const int2 currentPixel = PixelOf(id.xy);
    const float3 position = WorldAt(currentPixel, valid);
    if (wantReflection != 0) ResolveReflection(id.xy, position);
    if (wantOcclusion == 0 && wantBounce == 0) return;
    const float current = raw[id.xy];
    const float4 bounce = bounceRaw[id.xy];
    const bool keepBounce = wantBounce && bounce.a > 0;
    const float distance = valid ? length(position - Eye()) : 0;

    float blended = current;
    float3 previousBounce = 0;
    float bounceBlend = 1;
    float motionResponse = 0;
    float previousMoment = 0;
    float frames = 1;
    if (historyValid != 0 && valid) {
        // Where this surface was in the last frame's trace texels
        const float4 clip = mul(previousWorldToClip, float4(position, 1));
        if (clip.w > 1e-3) {
            const float2 ndc = clip.xy / clip.w;
            const float2 pixel = (ndc * float2(0.5, -0.5) + 0.5) * renderSize + previousJitter;
            const float2 texel = pixel * float2(traceSize) / float2(renderSize);
            const int2 base = int2(floor(texel));
            const float2 f = texel - base;
            const float expected = length(position - previousEye);
            float weight = 0, sum = 0, count = 0, momentSum = 0;
            float3 bounceSum = 0;
            [unroll] for (int i = 0; i < 4; ++i) {
                const int2 offset = int2(i & 1, i >> 1);
                const int2 tap = base + offset;
                if (any(tap < 0) || any(tap >= int2(traceSize))) continue;
                const float4 history = ReadHistory(tap);
                // The same surface: its distance from the last eye within 2 % (plus a little for near ones)
                if (history.z <= 0 || abs(history.y - expected) > 0.02 * expected + 2) continue;
                const float w = (offset.x ? f.x : 1 - f.x) * (offset.y ? f.y : 1 - f.y);
                weight += w;
                sum += w * history.x;
                count += w * history.z;
                momentSum += w * history.w;
                if (keepBounce) bounceSum += w * ReadBounce(tap);
            }
            if (weight > 0.25) {
                frames = min(count / weight + 1, 16);
                blended = lerp(sum / weight, current, 1 / frames);
                // The bounce's rays are fewer and noisier: a longer history
                if (keepBounce) {
                    const float2 displacement = (pixel - previousJitter) - (float2(currentPixel) - jitter);
                    const float2 traceMotion = displacement * float2(traceSize) / float2(renderSize);
                    motionResponse = smoothstep(0.5, 4.0, length(traceMotion));
                    previousBounce = bounceSum / weight;
                    previousMoment = momentSum / weight;
                    bounceBlend = 1 / min(frames * 2, 32);
                }
            }
        }
    }
    float3 blendedBounce = 0;
    float moment = 0, variance = 0;
    if (keepBounce) {
        // Relative to the neighbours, so the dark is covered too (the dots of a turn were bounce rays of a place just
        // come into view, too dim for a fixed threshold). The history only loses what stands far above this frame's
        // rays: four rays a texel are mostly dark or mostly lit by chance, and a tight clamp would make it flicker.
        const bool fresh = bounceBlend >= 1;
        const Neighbourhood around = GatherNeighbourhood(id.xy, bounce.a, false, 0, bounce.rgb, fresh);
        const float historyLimit = max(around.limit * 2, RadiancePeak(around.mean + 4 * around.sigma));
        const float3 limitedBounce = LimitRadiance(bounce.rgb, around.limit);
        // Ease in the individual texel as it accumulates samples; a single lucky ray
        // in frame two of a disocclusion is almost as noisy as one in frame one.
        const float bootstrap = around.count >= 3 ? saturate((5 - frames) * 0.25) : 0;
        // A reprojected surface can pass the depth test but carry stale lighting. Only speed up
        // when neighbouring rays agree on the change. Use their filtered colour for the faster update.
        float response = 0;
        if (motionResponse > 0 && around.count >= 3) {
            const float3 excess = abs(previousBounce - around.mean) - 1.5 * around.sigma;
            const float3 scale = max(max(previousBounce, around.mean), 0.01);
            response = motionResponse * smoothstep(0.1, 0.6, RadiancePeak(excess / scale));
        }
        bounceBlend = lerp(bounceBlend, max(bounceBlend, 0.25), response);
        const float3 estimate = lerp(limitedBounce, LimitRadiance(around.mean, around.limit), max(bootstrap, response));
        blendedBounce = lerp(LimitRadiance(previousBounce, historyLimit), estimate, bounceBlend);
        // The bounce's brightness spread for Atrous: from its moments over the frames (second moment in the
        // occlusion history's .w), and where the history is short from this frame's neighbours
        const float sampleLuma = Luma(estimate);
        moment = lerp(previousMoment, sampleLuma * sampleLuma, bounceBlend);
        const float mean = Luma(blendedBounce);
        variance = max(0, moment - mean * mean);
        const float spatial = Luma(around.sigma);
        if (frames < 4) variance = max(variance, spatial * spatial * (4 / frames));
    }
    const float4 result = float4(blended, distance, valid ? frames : 0, moment);
    const float4 bounceResult = float4(blendedBounce, variance);
    if (parity == 0) {
        historyB[id.xy] = result;
        bounceB[id.xy] = bounceResult;
    } else {
        historyA[id.xy] = result;
        bounceA[id.xy] = bounceResult;
    }
}

// Atrous: the bounce filtered as SVGF does (Schied et al. 2017), four passes with taps 1, 2, 4 and 8 trace texels apart
// on a 5x5 B3 spline. A neighbour counts by its distance from the eye (the same surface) and by how far its brightness
// is from the texel's, measured in the texel's own spread: where the frames have settled (small spread) edges and
// detail stay, where they have not (a place just come into view, the dots of a turn) the passes blur wide. The spread
// goes along (weights squared). Pass 0 reads this frame's history and writes bounceRaw, 1 writes the history buffer
// this frame read (free until the next frame), 2 bounceRaw, 3 that buffer again, where Spatial takes it.
float4 AtrousRead(int2 texel, uint iteration)
{
    texel = clamp(texel, int2(0, 0), int2(traceSize) - 1);
    if (iteration == 0) return parity == 0 ? bounceB[texel] : bounceA[texel];
    if (iteration == 2) return parity == 0 ? bounceA[texel] : bounceB[texel];
    return bounceRaw[texel];
}

void AtrousWrite(uint2 texel, uint iteration, float4 value)
{
    if (iteration == 0 || iteration == 2) bounceRaw[texel] = value;
    else if (parity == 0) bounceA[texel] = value;
    else bounceB[texel] = value;
}

float3 AtrousNormal(int2 texel)
{
    if (reflectionNormalMode == 0) return 0;
    const float4 encoded = reflectionNormals[PixelOf(uint2(texel))];
    if (encoded.a <= 0.5) return 0;
    const float3 decoded = reflectionNormalMode == 2 ? DecodeSrgb(encoded.rgb) : encoded.rgb;
    const float3 n = decoded * 2 - 1;
    const float lenSq = dot(n, n);
    return lenSq > 0.25 ? n * rsqrt(lenSq) : 0;
}

[numthreads(8, 8, 1)]
void Atrous(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize) || wantBounce == 0) return;
    const uint iteration = atrousPass;
    const int step = int(atrousStep);
    const float4 centre = AtrousRead(int2(id.xy), iteration);
    // This frame's history: .y the distance from the eye, .z the frames behind it
    const float4 guide = parity == 0 ? historyB[id.xy] : historyA[id.xy];
    if (guide.z <= 0) {
        AtrousWrite(id.xy, iteration, centre);
        return;
    }
    const float3 centreNormal = AtrousNormal(int2(id.xy));
    const bool hasCentreNormal = dot(centreNormal, centreNormal) > 0.5;
    // The spread around the texel, a little smoothed so one noisy estimate does not decide
    float spread = 0, spreadWeight = 0;
    [unroll] for (int i = 0; i < 9; ++i) {
        const int2 offset = int2(i % 3 - 1, i / 3 - 1);
        const float k = (offset.x == 0 ? 2.0 : 1.0) * (offset.y == 0 ? 2.0 : 1.0);
        spread += k * AtrousRead(int2(id.xy) + offset, iteration).a;
        spreadWeight += k;
    }
    const float brightness = Luma(centre.rgb);
    const float centreSpread = max(spread / spreadWeight, 0);
    // A slanted surface's distance changes with the tap's spacing
    const float distanceScale = (0.006 * guide.y + 1) * float(step);
    static const float kernel[3] = {0.375, 0.25, 0.0625};
    float3 sum = 0;
    float weight = 0, variance = 0;
    [unroll] for (int y = -2; y <= 2; ++y) {
        [unroll] for (int x = -2; x <= 2; ++x) {
            const int2 tap = int2(id.xy) + int2(x, y) * step;
            if (any(tap < 0) || any(tap >= int2(traceSize))) continue;
            const float4 neighbourGuide = parity == 0 ? historyB[tap] : historyA[tap];
            if (neighbourGuide.z <= 0) continue;
            float normalWeight = 1;
            if (hasCentreNormal) {
                const float3 tapNormal = AtrousNormal(tap);
                if (dot(tapNormal, tapNormal) > 0.5) normalWeight = pow(saturate(dot(centreNormal, tapNormal)), 16);
            }
            const float4 value = AtrousRead(tap, iteration);
            // Brightness: how far apart the two are against both their spreads, a statistical test as in
            // denoisers that weigh means with their variances; a settled, sure texel keeps its value
            const float difference = Luma(value.rgb) - brightness;
            const float spreads = centreSpread + max(value.a, 0) + 1e-6;
            const float w = kernel[abs(x)] * kernel[abs(y)] * normalWeight *
                exp(-abs(neighbourGuide.y - guide.y) / distanceScale) *
                exp(-difference * difference / (8 * spreads));
            sum += w * value.rgb;
            variance += w * w * value.a;
            weight += w;
        }
    }
    AtrousWrite(id.xy, iteration, weight > 0 ? float4(sum / weight, variance / (weight * weight)) : centre);
}

[numthreads(8, 8, 1)]
void Spatial(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize)) return;
    if (writeGame & 4) FilterReflection(id.xy);
    if (wantOcclusion == 0 && wantBounce == 0) return;
    // The histories this frame wrote
    const float4 centre = parity == 0 ? historyB[id.xy] : historyA[id.xy];
    if (centre.z <= 0) {
        occlusion[id.xy] = 1;
        if (writeGame & 1) gameOcclusion[id.xy] = float4(1, 0, 0, 0);
        if (writeGame & 2) gameBounce[id.xy] = 0;
        return;
    }
    // Fewer frames behind it, wider blur weight on the neighbours; the bounce always blurs wider
    const float spread = 1.5 + 2.0 / centre.z;
    float weight = 0, sum = 0, bounceWeight = 0;
    float3 bounceSum = 0;
    [unroll] for (int y = -2; y <= 2; ++y) {
        [unroll] for (int x = -2; x <= 2; ++x) {
            const int2 tap = clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(traceSize) - 1);
            const float4 neighbour = parity == 0 ? historyB[tap] : historyA[tap];
            if (neighbour.z <= 0) continue;
            const float same = exp(-abs(neighbour.y - centre.y) / (0.01 * centre.y + 1));
            const float w = exp(-(x * x + y * y) / (2 * spread * spread)) * same;
            weight += w;
            sum += w * neighbour.x;
            if (wantBounce != 0 && atrousStep == 0) {
                const float wb = exp(-(x * x + y * y) / (2 * 2.5 * 2.5)) * same;
                bounceWeight += wb;
                bounceSum += wb * (parity == 0 ? bounceB[tap] : bounceA[tap]).rgb;
            }
        }
    }
    const float result = sum / max(weight, 1e-4);
    // After Atrous the bounce is filtered already: its last pass wrote the history buffer this frame read
    const float3 bounce = atrousStep != 0 ? (parity == 0 ? bounceA[id.xy] : bounceB[id.xy]).rgb : bounceSum / max(bounceWeight, 1e-4);
    occlusion[id.xy] = result;
    // The bounce's result goes where Show and the game read it: this frame's raw bounce is spent by now
    bounceRaw[id.xy] = float4(bounce, 0);
    if (writeGame != 0) {
        bool valid;
        const float3 position = WorldAt(PixelOf(id.xy), valid);
        const float viewDepth = valid ? dot(float4(worldToClip[3]), float4(position, 1)) : 0;
        if (writeGame & 1) gameOcclusion[id.xy] = float4(result, 0, 0, viewDepth);
        if (writeGame & 2) gameBounce[id.xy] = float4(bounce, viewDepth);
    }
}

[numthreads(8, 8, 1)]
void Show(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= outputSize)) return;
    if (view == 1 && id.x >= outputSize.x / 2) return;
    const float2 texel = (float2(id.xy) + 0.5) * float2(traceSize) / float2(outputSize) - 0.5;
    const int2 last = int2(traceSize) - 1;
    if (view == 3) {
        // The offset as a share of the distance: green within 0.1 %; red the scene nearer than the depth, yellow
        // further, brightness from 0.1 % (dim) to 2 % (full), with a dark band at every 0.25 % so the share can be
        // counted on a screenshot; blue no hit. Bytes in the back buffer's order: blue in .r
        const float share = raw[clamp(int2(round(texel)), int2(0, 0), last)];
        const float percent = abs(share) * 100;
        const float band = frac(percent / 0.25) < 0.08 ? 0.4 : 1.0;
        const float level = (saturate((percent - 0.1) / 1.9) * 0.7 + 0.3) * band;
        float3 rgb = share >= 999 ? float3(0, 0, 1) : percent < 0.1 ? float3(0, 1, 0) :
            share < 0 ? float3(level, 0, 0) : float3(level, level, 0);
        outputBgra[id.xy] = float4(rgb.b, rgb.g, rgb.r, 1);
        return;
    }
    // Bilinear from four loads
    const int2 base = int2(floor(texel));
    const float2 f = texel - base;
    const int2 taps[4] = {clamp(base, int2(0, 0), last), clamp(base + int2(1, 0), int2(0, 0), last),
        clamp(base + int2(0, 1), int2(0, 0), last), clamp(base + int2(1, 1), int2(0, 0), last)};
    // A thin dark line at the split
    const float edge = view == 1 && id.x + 2 >= outputSize.x / 2 ? 0.0 : 1.0;
    if (view == 4 || view == 5) {
        // The bounce, brightened and back to the display's gamma
        float3 rgb;
        if (view == 5) {
            const int2 at = clamp(int2(round(texel)), int2(0, 0), last);
            const float4 reflection = parity == 0 ? reflectionHistoryA[at] : reflectionHistoryB[at];
            rgb = reflection.a > 0.08 ? sqrt(saturate(reflection.rgb)) : 0;
        } else {
            rgb = sqrt(saturate(lerp(lerp(bounceRaw[taps[0]].rgb, bounceRaw[taps[1]].rgb, f.x),
                lerp(bounceRaw[taps[2]].rgb, bounceRaw[taps[3]].rgb, f.x), f.y) * 4));
        }
        outputBgra[id.xy] = float4(rgb.b, rgb.g, rgb.r, 1);
        return;
    }
    const float visible = lerp(lerp(occlusion[taps[0]], occlusion[taps[1]], f.x), lerp(occlusion[taps[2]], occlusion[taps[3]], f.x), f.y);
    outputBgra[id.xy] = float4(visible.xxx * edge, 1);
}
