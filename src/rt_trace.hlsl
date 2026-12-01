// The helper's ray-traced passes, compiled by build_fsr_replay.py with dxc (cs_6_5) into rt_trace.h.
// Inline ray queries (DXR 1.1) against the top level rt_server.hpp builds from the game's scene. Everything here runs
// at half the render size ("trace texels"); every texture but the depth stays in the unordered-access state, read with
// loads (and a bilinear of four where needed), so the passes need only UAV barriers between them.
//
// Trace: raw ambient occlusion. Each texel's surface is the view ray's first hit in the traced scene (or the depth's,
// where the scene lacks it); its normal from the neighbouring depths. Rays leave over the cosine-weighted hemisphere
// and count what they hit within reach, nearer hits weighing more. View 3 writes the alignment check instead.
// Temporal: the raw occlusion blended into the history, which is found by taking the texel's world position into the
// last frame's camera; history whose distance from the last eye disagrees (newly seen places, moving things) is dropped.
// Spatial: a 5x5 blur of the history that keeps to surfaces of about the same distance; with writeGame, also into the
// game's copy with the view depth (.a, 0 where there is no surface), which the game's indirect light upsamples.
// Show: the result over the left half (or all) of FSR's output.

cbuffer Constants : register(b0)
{
    row_major float4x4 clipToWorld;
    uint2 renderSize;
    uint2 traceSize;
    uint2 outputSize;
    uint frame;
    uint view;          // 1 occlusion on the left half, 2 on the whole frame, 3 the alignment check
    float reach;        // game units
    float bias;         // game units the rays start off the surface
    uint rays;
    uint historyValid;  // 0 after a camera cut or on the first frame
    float2 jitter;      // this frame's shift of the scene in render pixels, x right and y down
    uint parity;        // which history is read (0: A, 1: B); the other is written
    uint writeGame;     // Spatial also writes the game's copy
    row_major float4x4 previousWorldToClip;
    float3 previousEye;
    float padding2;
    float4 viewRow;     // the last row of world to clip: a point's view depth
};

RaytracingAccelerationStructure scene : register(t0);
Texture2D<float> depth : register(t1);
RWTexture2D<float> occlusion : register(u0);       // the denoised result
RWTexture2D<unorm float4> outputBgra : register(u1);
RWTexture2D<float> raw : register(u2);             // this frame's rays
RWTexture2D<float4> historyA : register(u3);       // x occlusion, y distance from the eye, z frames blended
RWTexture2D<float4> historyB : register(u4);
RWTexture2D<float4> gameOcclusion : register(u5); // the result with its view depth, as the game's occlusion history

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

[numthreads(8, 8, 1)]
void Trace(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize)) return;
    const int2 pixel = PixelOf(id.xy);
    bool valid;
    const float3 position = WorldAt(pixel, valid);
    if (!valid) {
        raw[id.xy] = view == 3 ? 1000 : 1;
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
    // the scene has them (view 3 measures it), enough for occlusion rays started from the depth to begin behind the
    // very surface they leave. Where the scene has the pixel's surface the rays start on its hit; from the depth only
    // where the scene lacks it (characters, the weapon in hand).
    const float distance = length(position - eye);
    const float3 forward = (position - eye) / distance;
    float hit = -1;
    {
        RayDesc ray;
        ray.Origin = eye;
        ray.Direction = forward;
        ray.TMin = 0;
        ray.TMax = distance * 1.05 + 50;
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
        query.TraceRayInline(scene, RAY_FLAG_NONE, 0xff, ray);
        query.Proceed();
        if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT) hit = query.CommittedRayT();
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
        const float u = Random(state), v = Random(state);
        const float radius = sqrt(u), angle = 6.2831853 * v;
        const float3 direction = tangent * (radius * cos(angle)) + bitangent * (radius * sin(angle)) + normal * sqrt(1 - u);

        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = direction;
        ray.TMin = 0;
        ray.TMax = reach;
        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
        query.TraceRayInline(scene, RAY_FLAG_NONE, 0xff, ray);
        query.Proceed();
        if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            occluded += 1 - query.CommittedRayT() / reach;
    }
    raw[id.xy] = 1 - occluded / max(rays, 1u);
}

float4 ReadHistory(int2 texel)
{
    texel = clamp(texel, int2(0, 0), int2(traceSize) - 1);
    return parity == 0 ? historyA[texel] : historyB[texel];
}

[numthreads(8, 8, 1)]
void Temporal(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize)) return;
    const float current = raw[id.xy];
    bool valid;
    const float3 position = WorldAt(PixelOf(id.xy), valid);
    const float distance = valid ? length(position - Eye()) : 0;

    float blended = current;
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
            }
            if (weight > 0.25) {
                const float previous = sum / weight;
                frames = min(count / weight + 1, 16);
                blended = lerp(previous, current, 1 / frames);
            }
        }
    }
    const float4 result = float4(blended, distance, valid ? frames : 0, 0);
    if (parity == 0) historyB[id.xy] = result;
    else historyA[id.xy] = result;
}

[numthreads(8, 8, 1)]
void Spatial(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= traceSize)) return;
    // The history this frame wrote
    const float4 centre = parity == 0 ? historyB[id.xy] : historyA[id.xy];
    if (centre.z <= 0) {
        occlusion[id.xy] = 1;
        if (writeGame != 0) gameOcclusion[id.xy] = float4(1, 0, 0, 0);
        return;
    }
    // Fewer frames behind it, wider blur weight on the neighbours
    const float spread = 1.5 + 2.0 / centre.z;
    float weight = 0, sum = 0;
    [unroll] for (int y = -2; y <= 2; ++y) {
        [unroll] for (int x = -2; x <= 2; ++x) {
            const int2 tap = clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(traceSize) - 1);
            const float4 neighbour = parity == 0 ? historyB[tap] : historyA[tap];
            if (neighbour.z <= 0) continue;
            const float w = exp(-(x * x + y * y) / (2 * spread * spread)) *
                exp(-abs(neighbour.y - centre.y) / (0.01 * centre.y + 1));
            weight += w;
            sum += w * neighbour.x;
        }
    }
    const float result = sum / max(weight, 1e-4);
    occlusion[id.xy] = result;
    if (writeGame != 0) {
        bool valid;
        const float3 position = WorldAt(PixelOf(id.xy), valid);
        gameOcclusion[id.xy] = float4(result, 0, 0, valid ? dot(viewRow, float4(position, 1)) : 0);
    }
}

[numthreads(8, 8, 1)]
void Show(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= outputSize)) return;
    if (view == 1 && id.x >= outputSize.x / 2) return;
    const float2 texel = (float2(id.xy) + 0.5) * float2(traceSize) / float2(outputSize) - 0.5;
    if (view == 3) {
        // The offset as a share of the distance: green within 0.1 %; red the scene nearer than the depth, yellow
        // further, brightness from 0.1 % (dim) to 2 % (full), with a dark band at every 0.25 % so the share can be
        // counted on a screenshot; blue no hit. Bytes in the back buffer's order: blue in .r
        const float share = raw[clamp(int2(round(texel)), int2(0, 0), int2(traceSize) - 1)];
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
    const int2 last = int2(traceSize) - 1;
    const float a = occlusion[clamp(base, int2(0, 0), last)];
    const float b = occlusion[clamp(base + int2(1, 0), int2(0, 0), last)];
    const float c = occlusion[clamp(base + int2(0, 1), int2(0, 0), last)];
    const float d = occlusion[clamp(base + int2(1, 1), int2(0, 0), last)];
    const float visible = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
    // A thin dark line at the split
    const float edge = view == 1 && id.x + 2 >= outputSize.x / 2 ? 0.0 : 1.0;
    outputBgra[id.xy] = float4(visible.xxx * edge, 1);
}
