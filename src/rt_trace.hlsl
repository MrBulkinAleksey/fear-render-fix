// The helper's ray-traced passes, compiled by build_fsr_replay.py with dxc (cs_6_5) into rt_trace.h.
// Inline ray queries (DXR 1.1) against the top level rt_server.hpp builds from the game's scene.
//
// Trace: ambient occlusion at half the render size. Each pixel's surface comes from the depth FSR's Prepare pass
// decoded (device z), placed in the world by the inverse of the camera's view-projection; its normal from the
// neighbouring depths. Rays leave over the cosine-weighted hemisphere and count what they hit within reach, nearer
// hits weighing more.
// Show: the occlusion over the left half (or all) of FSR's output, for comparing with what the screen-space AO sees.
// View 3, the alignment check: one ray from the eye through each pixel, its first hit against the pixel's depth.

cbuffer Constants : register(b0)
{
    row_major float4x4 clipToWorld;
    uint2 renderSize;
    uint2 traceSize;
    uint2 outputSize;
    uint frame;
    uint view;          // Trace and Show: 1 occlusion on the left half, 2 on the whole frame, 3 the alignment check
    float reach;        // game units
    float bias;         // game units the rays start off the surface
    uint rays;
    uint padding;
};

RaytracingAccelerationStructure scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float> occlusionRead : register(t2);
RWTexture2D<float> occlusionWrite : register(u0);
RWTexture2D<unorm float4> outputBgra : register(u1);
SamplerState linearClamp : register(s0);

float3 WorldAt(int2 pixel, out bool valid)
{
    pixel = clamp(pixel, int2(0, 0), int2(renderSize) - 1);
    const float z = depth[pixel];
    valid = z < 1.0;
    // D3D9 pixel centres sit on integer coordinates, as in fsr_prepare.hlsl
    const float2 ndc = float2(pixel.x * (2.0 / renderSize.x) - 1, 1 - pixel.y * (2.0 / renderSize.y));
    const float4 world = mul(clipToWorld, float4(ndc, z, 1));
    return world.xyz / world.w;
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
    const int2 pixel = int2((id.xy * renderSize) / traceSize);
    bool valid;
    const float3 position = WorldAt(pixel, valid);
    if (!valid) {
        occlusionWrite[id.xy] = 1;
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
    // The eye is where clip w is 0 on the view axis: clip (0, 0, 1, 0) back into the world
    const float4 eyeClip = mul(clipToWorld, float4(0, 0, 1, 0));
    const float3 eye = eyeClip.xyz / eyeClip.w;
    if (dot(normal, eye - position) < 0) normal = -normal;

    if (view == 3) {
        // How far the scene's first hit is from the depth's surface along the view ray, in game units; 1000 a miss
        const float distance = length(position - eye);
        RayDesc ray;
        ray.Origin = eye;
        ray.Direction = (position - eye) / distance;
        ray.TMin = 0;
        ray.TMax = distance + 500;
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
        query.TraceRayInline(scene, RAY_FLAG_NONE, 0xff, ray);
        query.Proceed();
        occlusionWrite[id.xy] = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() - distance : 1000;
        return;
    }

    const float3 tangentSeed = abs(normal.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0);
    const float3 tangent = normalize(cross(tangentSeed, normal));
    const float3 bitangent = cross(normal, tangent);
    const float3 origin = position + normal * bias;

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
    occlusionWrite[id.xy] = 1 - occluded / max(rays, 1u);
}

[numthreads(8, 8, 1)]
void Show(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= outputSize)) return;
    if (view == 1 && id.x >= outputSize.x / 2) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(outputSize);
    if (view == 3) {
        // Green: the scene lies on the depth (within 2 units); red: it is nearer than the depth by up to 50 units,
        // yellow: further; blue: no hit. Bytes in the back buffer's order: blue in .r
        const uint2 at = min(uint2(uv * float2(traceSize)), traceSize - 1);
        const float offset = occlusionRead[at];
        float3 rgb = offset >= 999 ? float3(0, 0, 1) : abs(offset) < 2 ? float3(0, 1, 0) :
            offset < 0 ? float3(saturate(-offset / 50) * 0.7 + 0.3, 0, 0) : float3(1, 1, 0) * (saturate(offset / 50) * 0.7 + 0.3);
        outputBgra[id.xy] = float4(rgb.b, rgb.g, rgb.r, 1);
        return;
    }
    const float visible = occlusionRead.SampleLevel(linearClamp, uv, 0);
    // A thin dark line at the split
    const float edge = view == 1 && id.x + 2 >= outputSize.x / 2 ? 0.0 : 1.0;
    outputBgra[id.xy] = float4(visible.xxx * edge, 1);
}
