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
// Show: the occlusion (views 1, 2) or the bounce (view 4) over the left half (or all) of FSR's output.

struct PointLight
{
    float3 position;
    float inverseRadius;
    float3 color;
    uint type;
    row_major float4x4 projection;
    float4 nearPlane;
    uint texture;
    uint3 padding;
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
    uint writeGame;     // 1: Spatial writes the game's occlusion copy, 2: its bounce copy too (bits)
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
    uint useNativeColor;
    uint shadowLightCount;
    PointLight lights[12];
};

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
RWTexture2D<uint> reflectionRadiance : register(u13);

float3 WorldAt(int2 pixel, out bool valid)
{
    pixel = clamp(pixel, int2(0, 0), int2(renderSize) - 1);
    const float z = depth[pixel];
    valid = z < 1.0;
    // D3D9 pixel centres sit on integer coordinates, as in fsr_prepare.hlsl. The depth was drawn with FSR's shift:
    // a pixel holds the surface the unshifted camera sees that many pixels the other way
    const float2 shifted = float2(pixel) - jitter;
    const float2 ndc = float2(shifted.x * (2.0 / renderSize.x) - 1, 1 - shifted.y * (2.0 / renderSize.y));
    const float4 world = mul(clipToWorld, float4(ndc, z, 1));
    return world.xyz / world.w;
}

int2 PixelOf(uint2 texel)
{
    return int2((texel * renderSize) / traceSize);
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
bool Solid(uint instance, uint primitive, float2 barycentrics)
{
    if (instance == 0) return true;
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
    return lerp(top, bottom, weight.y) > (info.w >> 16);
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
    uint primitive;
    float2 barycentrics;
};

float TraceNearest(RayDesc ray, bool readHit, bool readMaterial, out HitSurface surface)
{
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, 0xff, ray);
    uint tests = 0;
    while (query.Proceed()) {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            (++tests > AlphaTestsPerRay || Solid(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                query.CandidateTriangleBarycentrics())))
            query.CommitNonOpaqueTriangleHit();
    }
    surface = (HitSurface)0;
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return -1;
    if (readHit) {
        const uint group = query.CommittedInstanceContributionToHitGroupIndex();
        const uint level = 1u << 23; // rt_link::LevelHit
        const uint slot = group & ~level;
        if (slot > 0) {
            surface.slot = slot;
            surface.level = (group & level) != 0;
            surface.primitive = query.CommittedPrimitiveIndex();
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

float TraceNearest(RayDesc ray)
{
    HitSurface unused;
    return TraceNearest(ray, false, false, unused);
}

// Any hit's distance (not the nearest), or -1
float TraceAny(RayDesc ray)
{
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, 0xff, ray);
    uint tests = 0;
    while (query.Proceed()) {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            (++tests > AlphaTestsPerRay || Solid(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                query.CandidateTriangleBarycentrics())))
            query.CommitNonOpaqueTriangleHit();
    }
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : -1;
}

// The scene's light where a world point is visible. Reflections also fade this sample at the screen edge.
float LightAt(float3 world, float3 eye, bool reflection, out float3 light)
{
    light = 0;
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
    if (!valid || abs(length(seen - eye) - expected) > tolerance) return 0;
    float3 color;
    [branch] if (useNativeColor) color = nativeColor[at].bgr;
    else color = sceneColor[at].rgb;
    light = color * color;
    const float2 edge = 0.5 - abs((pixel + 0.5) / renderSize - 0.5);
    return reflection ? smoothstep(0, 0.075, min(edge.x, edge.y)) : 1;
}

// Cache camera samples for level triangles in world space. A slot contains a fingerprint and one atomic RGB sample
// in the scene's original display encoding, so racing stores cannot pair a colour with a different point's key.
uint RadianceKey(int3 cell, HitSurface surface)
{
    return Hash(asuint(cell.x) * 73856093u ^ asuint(cell.y) * 19349663u ^ asuint(cell.z) * 83492791u ^
        Hash(surface.slot * 65537u + surface.primitive));
}

uint2 RadianceTexel(uint key)
{
    return uint2(key & 1023u, (key >> 10) & 1023u);
}

uint RadianceTag(uint key)
{
    return 1 + ((key >> 20) % 2047u);
}

void StoreReflectionRadiance(uint key, float3 color)
{
    const uint3 rgb = uint3(round(sqrt(saturate(color)) * 127));
    const uint packed = (RadianceTag(key) << 21) | (rgb.b << 14) | (rgb.g << 7) | rgb.r;
    const uint2 at = RadianceTexel(key);
    uint unused;
    InterlockedExchange(reflectionRadiance[at], packed, unused);
}

bool ReadReflectionRadiance(uint key, out float3 color)
{
    const uint2 at = RadianceTexel(key);
    uint packed;
    InterlockedOr(reflectionRadiance[at], 0, packed);
    const float3 rgb = float3(packed & 127, (packed >> 7) & 127, (packed >> 14) & 127) / 127.0;
    color = rgb * rgb;
    return (packed >> 21) == RadianceTag(key);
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
    if (light.texture == 0) return 0;
    const float4 worldPosition = float4(world, 1);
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

// An occluded lamp must not use up a reflection's allowance of two contributing sources.
float3 LampRadiance(float3 world, float3 normal, float3 albedo, bool reflection)
{
    if (dot(normal, normal) < 0.5) return 0;
    uint4 best = 0;
    float4 rank = 0;
    float3 colors[4] = {(float3)0, (float3)0, (float3)0, (float3)0};
    [loop]
    for (uint i = 0; i < lightCount; ++i) {
        const PointLight light = lights[i];
        const float3 direction = light.position - world;
        const float distance = length(direction);
        const float normalized = distance * light.inverseRadius;
        if (normalized >= 1 || distance <= 24) continue;
        const float cosine = saturate(dot(normal, direction) / distance);
        if (cosine <= 0) continue;
        const float falloff = 1 - normalized * normalized * normalized * normalized;
        const float meters = distance * 0.01;
        const float attenuated = cosine * falloff * falloff / ((meters * meters + 2) * light.inverseRadius * 100);
        float3 color = ProjectedColor(light, world) * attenuated;
        float score = max(color.r, max(color.g, color.b));
        uint index = i;
        [unroll]
        for (uint j = 0; j < 4; ++j) {
            if (score <= rank[j]) continue;
            const uint nextIndex = best[j];
            const float nextScore = rank[j];
            const float3 nextColor = colors[j];
            best[j] = index;
            rank[j] = score;
            colors[j] = color;
            index = nextIndex;
            score = nextScore;
            color = nextColor;
        }
    }
    float3 result = 0;
    uint contributors = 0;
    [loop]
    for (uint selected = 0; selected < (reflection ? 4u : 2u); ++selected) {
        if (rank[selected] <= 0.0001) break;
        const PointLight light = lights[best[selected]];
        RayDesc shadow;
        shadow.Origin = world + normal * 1.5;
        const float3 toLight = light.position - shadow.Origin;
        const float distance = length(toLight);
        shadow.Direction = toLight / distance;
        shadow.TMin = 0;
        shadow.TMax = max(0, distance - 20);
        if (TraceAny(shadow) < 0) {
            result += colors[selected];
            if (++contributors == 2) break;
        }
    }
    return min(result * (albedo / 3.14159265), 1);
}

float3 HitRadiance(RayDesc ray, float3 eye, bool reflection, out bool covered)
{
    HitSurface surface;
    const float hit = TraceNearest(ray, true, true, surface);
    covered = false;
    if (hit < 0) return 0;
    const float3 world = ray.Origin + ray.Direction * hit;
    float3 shown;
    const float visible = LightAt(world, eye, reflection, shown);
    float confidence = visible;
    float3 measured = shown * visible;
    if (reflection && useNativeColor && surface.level) {
        const float3 cellPosition = world / 6;
        const int3 cell = int3(round(cellPosition));
        const uint key = RadianceKey(cell, surface);
        if (visible >= 0.6) {
            StoreReflectionRadiance(key, shown);
            measured = shown;
            confidence = 1;
        } else {
            float3 cached;
            float weight = ReadReflectionRadiance(key, cached) ? 1 : 0;
            if (weight <= 0) {
                const float3 offset = cellPosition - cell;
                const float3 axis = abs(offset);
                const int3 neighbour = axis.x >= max(axis.y, axis.z) ? int3(sign(offset.x), 0, 0) :
                    axis.y >= axis.z ? int3(0, sign(offset.y), 0) : int3(0, 0, sign(offset.z));
                weight = ReadReflectionRadiance(RadianceKey(cell + neighbour, surface), cached) ? 0.6 : 0;
            }
            weight *= 1 - visible;
            measured += cached * weight;
            confidence += weight;
        }
    }
    // A real hit still owns the reflection where native and reconstructed radiance are both dark.
    covered = reflection || visible > 0;
    const float falloff = 1 - smoothstep(ray.TMax * 0.8, ray.TMax, hit);
    const uint emissive = surface.material.z >> 16;
    if (confidence >= 0.999 && !emissive) return ExpandRadiance(measured, 0.25) * falloff;
    const uint diffuse = surface.material.z & 0xffffu;
    const float2 uv = surface.material.z ? SurfaceUv(surface) : 0;
    const float3 emission = emissive ? ExpandRadiance(SampleMaterial(emissive, 0, uv, true), 0) : 0;
    const float3 observed = ExpandRadiance(measured / max(confidence, 1e-4), 0.25);
    float3 light = max(observed, emission) * confidence;
    if (confidence < 1) {
        float3 rebuilt = 0;
        const uint ambient = reflection ? surface.material.w : 0;
        if (wantLampLight != 0 || ambient) {
            const float3 albedo = diffuse ? SampleMaterial(diffuse, 0, uv, true) : 0.18;
            if (ambient && diffuse) {
                const float3 tint = float3(ambient & 255, (ambient >> 8) & 255, (ambient >> 16) & 255) / 255.0;
                // Approximate the native ambient pass from the material and its own ambient colour.
                rebuilt += albedo * DecodeSrgb(tint);
            }
            if (wantLampLight != 0) rebuilt += LampRadiance(world, surface.normal, albedo, reflection);
        }
        light += (saturate(rebuilt) + emission) * (1 - confidence);
        covered = covered || any(rebuilt + emission > 1e-5);
    }
    return light * falloff;
}

float3 ReflectionNormal(int2 pixel, float3 geometric)
{
    if (reflectionNormalMode == 0) return geometric;
    const float4 encoded = reflectionNormals[pixel];
    if (encoded.a <= 0.5) return 0;
    float3 value = encoded.bgr;
    if (reflectionNormalMode == 2) value = DecodeSrgb(value);
    const float3 shading = normalize(value * 2 - 1);
    return dot(shading, geometric) > 0.15 ? shading : geometric;
}

[numthreads(8, 8, 1)]
void Trace(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize)) return;
    const int2 pixel = PixelOf(id.xy);
    bool valid;
    const float3 position = WorldAt(pixel, valid);
    if (!valid) {
        raw[id.xy] = view == 3 ? 1000 : 1;
        bounceRaw[id.xy] = 0;
        if (wantReflection != 0) {
            reflectionRaw[id.xy] = 0;
            if (writeGame & 4) gameReflection[id.xy] = 0;
        }
        return;
    }
    // The normal from the nearer neighbour on each axis, so edges take the surface the pixel is on
    bool unused;
    const float3 right = WorldAt(pixel + int2(1, 0), unused) - position;
    const float3 left = position - WorldAt(pixel - int2(1, 0), unused);
    const float3 down = WorldAt(pixel + int2(0, 1), unused) - position;
    const float3 up = position - WorldAt(pixel - int2(0, 1), unused);
    const float3 dx = dot(right, right) < dot(left, left) ? right : left;
    const float3 dy = dot(down, down) < dot(up, up) ? down : up;
    float3 normal = normalize(cross(dy, dx));
    const float3 eye = Eye();
    if (dot(normal, eye - position) < 0) normal = -normal;

    // The view ray's first hit in the traced scene. The depth puts surfaces about 0.5 % of the distance behind where
    // the scene has them (view 3 measures it), enough for rays started from the depth to begin behind the very surface
    // they leave. Where the scene has the pixel's surface the rays start on its hit; from the depth only where the scene
    // lacks it (characters out of the scene, the weapon in hand).
    const float distance = length(position - eye);
    const float3 forward = (position - eye) / distance;
    const bool observeRadiance = wantReflection && useNativeColor && ((id.x & 1) | ((id.y & 1) << 1)) == (frame & 3);
    HitSurface primary;
    float hit;
    {
        RayDesc ray;
        ray.Origin = eye;
        ray.Direction = forward;
        ray.TMin = 0;
        ray.TMax = distance * 1.05 + 50;
        hit = TraceNearest(ray, observeRadiance, false, primary);
    }
    if (view == 3) {
        // The hit's offset from the depth, a share of the distance (negative: the scene is nearer); 1000 no hit
        raw[id.xy] = hit >= 0 ? (hit - distance) / distance : 1000;
        return;
    }
    const bool onScene = hit >= 0 && abs(hit - distance) < max(4.0, 0.03 * distance);
    const float3 surface = onScene ? eye + forward * hit : position;
    if (observeRadiance && primary.level && abs(hit - distance) <= max(2, 0.01 * distance)) {
        const float3 color = nativeColor[pixel].bgr;
        StoreReflectionRadiance(RadianceKey(int3(round(surface / 6)), primary), color * color);
    }

    const float3 tangentSeed = abs(normal.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0);
    const float3 tangent = normalize(cross(tangentSeed, normal));
    const float3 bitangent = cross(normal, tangent);
    const float3 origin = surface + normal * (onScene ? bias : bias + 0.01 * distance);

    if (wantReflection != 0) {
        const float3 shading = ReflectionNormal(pixel, normal);
        const float viewDepth = dot(worldToClip[3], float4(position, 1));
        float3 reflection = 0;
        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = reflect(forward, shading);
        ray.TMin = 2;
        ray.TMax = 1200;
        bool covered = false;
        if (dot(shading, shading) > 0.5 && dot(ray.Direction, normal) > 0)
            reflection = HitRadiance(ray, eye, true, covered);
        const float4 value = float4(reflection, covered ? viewDepth : 0);
        reflectionRaw[id.xy] = value;
        if (writeGame & 4) gameReflection[id.xy] = value;
    }
    if (wantOcclusion == 0 && wantBounce == 0) return;
    uint state = Hash(id.x * 1973 + id.y * 9277 + frame * 26699);
    float occluded = 0;
    for (uint i = 0; i < rays; ++i) {
        RayDesc ray;
        ray.Origin = origin;
        const float u = Random(state), v = Random(state);
        ray.Direction = Hemisphere(normal, tangent, bitangent, float2(u, v));
        ray.TMin = 0;
        ray.TMax = reach;
        const float t = TraceAny(ray);
        if (t >= 0) occluded += 1 - t / reach;
    }
    raw[id.xy] = 1 - occluded / max(rays, 1u);

    float3 bounce = 0;
    if (wantBounce != 0) {
        const float rotation = Random(state);
        for (uint i = 0; i < bounceRays; ++i) {
            RayDesc ray;
            ray.Origin = origin;
            const float radiusSample = Random(state);
            const float azimuthSample = frac(rotation + (i + Random(state)) / bounceRays);
            ray.Direction = Hemisphere(normal, tangent, bitangent, float2(radiusSample, azimuthSample));
            ray.TMin = 0;
            ray.TMax = bounceReach;
            bool covered;
            bounce += HitRadiance(ray, eye, false, covered);
        }
        bounce /= max(bounceRays, 1u);
    }
    bounceRaw[id.xy] = float4(bounce, 0);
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

[numthreads(8, 8, 1)]
void ShadowMaps(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(3, 2) * shadowFaceSize)) return;
    const uint2 tile = id.xy / shadowFaceSize;
    const float2 uv = (float2(id.xy % shadowFaceSize) + 0.5) * (2.0 / shadowFaceSize) - 1;
    const float3 direction = normalize(CubeDirection(tile.x + 3 * tile.y, uv));
    float4 radialDepth = 1;
    [loop]
    for (uint i = 0; i < shadowLightCount; ++i) {
        const PointLight light = lights[i];
        RayDesc ray;
        ray.Origin = light.position;
        ray.Direction = direction;
        ray.TMin = 20;
        ray.TMax = rcp(light.inverseRadius);
        if (ray.TMax <= ray.TMin) continue;
        const float t = TraceNearest(ray);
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

[numthreads(8, 8, 1)]
void Temporal(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize)) return;
    const float current = raw[id.xy];
    const float3 currentBounce = bounceRaw[id.xy].rgb;
    bool valid;
    const float3 position = WorldAt(PixelOf(id.xy), valid);
    const float distance = valid ? length(position - Eye()) : 0;

    float blended = current;
    float3 blendedBounce = currentBounce;
    float frames = 1;
    if (historyValid != 0 && valid) {
        // Where this surface was in the last frame's trace texels
        const float4 clip = mul(previousWorldToClip, float4(position, 1));
        if (clip.w > 1e-3) {
            const float2 ndc = clip.xy / clip.w;
            const float2 pixel = float2((ndc.x + 1) * 0.5 * renderSize.x, (1 - ndc.y) * 0.5 * renderSize.y);
            const float2 texel = pixel * float2(traceSize) / float2(renderSize);
            const int2 base = int2(floor(texel));
            const float2 f = texel - base;
            const float expected = length(position - previousEye);
            float weight = 0, sum = 0, count = 0;
            float3 bounceSum = 0;
            [unroll] for (int i = 0; i < 4; ++i) {
                const int2 offset = int2(i & 1, i >> 1);
                const int2 tap = base + offset;
                if (any(tap < 0) || any(tap >= int2(traceSize))) continue;
                const float4 history = ReadHistory(tap);
                // The same surface: its distance from the last eye within 2 % (plus a little for near ones)
                if (abs(history.y - expected) > 0.02 * expected + 2) continue;
                const float w = (offset.x ? f.x : 1 - f.x) * (offset.y ? f.y : 1 - f.y);
                weight += w;
                sum += w * history.x;
                count += w * history.z;
                if (wantBounce != 0) bounceSum += w * ReadBounce(tap);
            }
            if (weight > 0.25) {
                frames = min(count / weight + 1, 16);
                blended = lerp(sum / weight, current, 1 / frames);
                // The bounce's rays are fewer and noisier: a longer history
                if (wantBounce != 0) blendedBounce = lerp(bounceSum / weight, currentBounce, 1 / min(frames * 2, 32));
            }
        }
    }
    const float4 result = float4(blended, distance, valid ? frames : 0, 0);
    const float4 bounceResult = float4(blendedBounce, 0);
    if (parity == 0) {
        historyB[id.xy] = result;
        bounceB[id.xy] = bounceResult;
    } else {
        historyA[id.xy] = result;
        bounceA[id.xy] = bounceResult;
    }
}

[numthreads(8, 8, 1)]
void Spatial(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize)) return;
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
            if (wantBounce != 0) {
                const float wb = exp(-(x * x + y * y) / (2 * 2.5 * 2.5)) * same;
                bounceWeight += wb;
                bounceSum += wb * (parity == 0 ? bounceB[tap] : bounceA[tap]).rgb;
            }
        }
    }
    const float result = sum / max(weight, 1e-4);
    const float3 bounce = bounceSum / max(bounceWeight, 1e-4);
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
        const float3 rgb = view == 5 ? sqrt(saturate(reflectionRaw[clamp(int2(round(texel)), int2(0, 0), last)].rgb)) :
            sqrt(saturate(lerp(lerp(bounceRaw[taps[0]].rgb, bounceRaw[taps[1]].rgb, f.x),
                lerp(bounceRaw[taps[2]].rgb, bounceRaw[taps[3]].rgb, f.x), f.y) * 4));
        outputBgra[id.xy] = float4(rgb.b, rgb.g, rgb.r, 1);
        return;
    }
    const float visible = lerp(lerp(occlusion[taps[0]], occlusion[taps[1]], f.x), lerp(occlusion[taps[2]], occlusion[taps[3]], f.x), f.y);
    outputBgra[id.xy] = float4(visible.xxx * edge, 1);
}
