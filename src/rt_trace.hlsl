// The helper's ray-traced passes, compiled by build_fsr_replay.py with dxc (cs_6_5) into rt_trace.h.
// Inline ray queries (DXR 1.1) against the top level rt_server.hpp builds from the game's scene. Everything here runs
// at half the render size ("trace texels"); every texture but the depth and the scene stays in the unordered-access
// state, read with loads (and a bilinear of four where needed), so the passes need only UAV barriers between them.
//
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
    float2 padding;
};

RaytracingAccelerationStructure scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> sceneColor : register(t2);       // the scene before FSR, RGBA
// Alpha tested geometry, indexed by InstanceID minus one (zero is solid). Each entry gives the first
// UV, first texel word, width, and height packed with AlphaRef. UVs are six floats per triangle.
ByteAddressBuffer alphaInfo : register(t3);
ByteAddressBuffer alphaUv : register(t4);
ByteAddressBuffer alphaTexels : register(t5);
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

float3 Hemisphere(float3 normal, float3 tangent, float3 bitangent, inout uint state)
{
    const float u = Random(state), v = Random(state);
    const float radius = sqrt(u), angle = 6.2831853 * v;
    return tangent * (radius * cos(angle)) + bitangent * (radius * sin(angle)) + normal * sqrt(1 - u);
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
float TraceNearest(RayDesc ray)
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
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : -1;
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

// The scene's light where a world point is seen on screen, or false where it is off screen or hidden there
bool LightAt(float3 world, float3 eye, out float3 light)
{
    light = 0;
    const float4 clip = mul(worldToClip, float4(world, 1));
    if (clip.w <= 1e-3) return false;
    const float2 ndc = clip.xy / clip.w;
    // Back to the shifted pixel the depth and scene were drawn at
    const float2 pixel = float2((ndc.x + 1) * 0.5 * renderSize.x, (1 - ndc.y) * 0.5 * renderSize.y) + jitter;
    const int2 at = int2(round(pixel));
    if (any(at < 0) || any(at >= int2(renderSize))) return false;
    bool valid;
    const float3 seen = WorldAt(at, valid);
    const float expected = length(world - eye);
    if (!valid || abs(length(seen - eye) - expected) > 0.03 * expected + 4) return false;
    const float3 color = sceneColor[at].rgb;
    light = color * color;
    return true;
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
    float hit;
    {
        RayDesc ray;
        ray.Origin = eye;
        ray.Direction = forward;
        ray.TMin = 0;
        ray.TMax = distance * 1.05 + 50;
        hit = TraceNearest(ray);
    }
    if (view == 3) {
        // The hit's offset from the depth, a share of the distance (negative: the scene is nearer); 1000 no hit
        raw[id.xy] = hit >= 0 ? (hit - distance) / distance : 1000;
        return;
    }
    const bool onScene = hit >= 0 && abs(hit - distance) < max(4.0, 0.03 * distance);
    const float3 surface = onScene ? eye + forward * hit : position;

    const float3 tangentSeed = abs(normal.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0);
    const float3 tangent = normalize(cross(tangentSeed, normal));
    const float3 bitangent = cross(normal, tangent);
    const float3 origin = surface + normal * (onScene ? bias : bias + 0.01 * distance);

    uint state = Hash(id.x * 1973 + id.y * 9277 + frame * 26699);
    float occluded = 0;
    for (uint i = 0; i < rays; ++i) {
        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = Hemisphere(normal, tangent, bitangent, state);
        ray.TMin = 0;
        ray.TMax = reach;
        const float t = TraceAny(ray);
        if (t >= 0) occluded += 1 - t / reach;
    }
    raw[id.xy] = 1 - occluded / max(rays, 1u);

    float3 bounce = 0;
    if (wantBounce != 0) {
        for (uint i = 0; i < bounceRays; ++i) {
            RayDesc ray;
            ray.Origin = origin;
            ray.Direction = Hemisphere(normal, tangent, bitangent, state);
            ray.TMin = 0;
            ray.TMax = bounceReach;
            const float t = TraceNearest(ray);
            if (t < 0) continue;
            float3 light;
            if (LightAt(ray.Origin + ray.Direction * t, eye, light)) bounce += light;
        }
        bounce /= max(bounceRays, 1u);
    }
    bounceRaw[id.xy] = float4(bounce, 0);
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
    if (view == 4) {
        // The bounce, brightened and back to the display's gamma
        const float3 bounce = lerp(lerp(bounceRaw[taps[0]].rgb, bounceRaw[taps[1]].rgb, f.x),
            lerp(bounceRaw[taps[2]].rgb, bounceRaw[taps[3]].rgb, f.x), f.y);
        const float3 rgb = sqrt(saturate(bounce * 4));
        outputBgra[id.xy] = float4(rgb.b, rgb.g, rgb.r, 1);
        return;
    }
    const float visible = lerp(lerp(occlusion[taps[0]], occlusion[taps[1]], f.x), lerp(occlusion[taps[2]], occlusion[taps[3]], f.x), f.y);
    outputBgra[id.xy] = float4(visible.xxx * edge, 1);
}
