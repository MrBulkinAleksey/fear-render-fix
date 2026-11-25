// Local visibility, appended to the point light's own pixel shader.
sampler2D PackedDepth : register(s15);
float4 FrameDepth : register(c210);   // inverse render size, clip depth scale, clip Z intercept
float4 Light : register(c211);        // light clip X, Y, W, and the slope of clip Z from W
float4 ClipToWorld[3] : register(c212); // maps clip X/Y/W differences to game units; [0].w: the frame's noise turn,
                                        // [1].w: 1 / the steps that make a full shadow
float4 Contact : register(c215);      // length, thickness, strength, surface offset in game units

float ClipW(float2 uv)
{
    float z = dot(tex2Dlod(PackedDepth, float4(uv, 0, 0)).rgb, float3(1, 1.0 / 256, 1.0 / 65536)) * FrameDepth.z;
    return z > 0 ? (z - FrameDepth.w) / Light.w : 0;
}

float3 ClipPosition(float2 pixel, float w)
{
    return float3((pixel * FrameDepth.xy * float2(2, -2) + float2(-1, 1)) * w, w);
}

// Reconstruct the receiver plane from the nearer depth difference in each direction.
// A tap on the continuation of that plane cannot be a blocker.
float3 ReceiverNormal(float2 pixel, float2 uv, float3 position)
{
    float2 x = float2(1, 0);
    float2 y = float2(0, 1);
    float left = ClipW(uv - x * FrameDepth.xy);
    float right = ClipW(uv + x * FrameDepth.xy);
    float up = ClipW(uv - y * FrameDepth.xy);
    float down = ClipW(uv + y * FrameDepth.xy);
    float2 direction = float2(abs(left - position.z) < abs(right - position.z) ? -1 : 1,
                              abs(up - position.z) < abs(down - position.z) ? -1 : 1);
    float wx = direction.x < 0 ? left : right;
    float wy = direction.y < 0 ? up : down;
    if (min(wx, wy) <= 0) return 0;
    float3 dx = ClipPosition(pixel + x * direction.x, wx) - position;
    float3 dy = ClipPosition(pixel + y * direction.y, wy) - position;
    float3 normal = cross(dx, dy);
    normal *= rsqrt(max(dot(normal, normal), 1.0e-6));
    return dot(normal, position) > 0 ? -normal : normal;
}

float4 ContactVisibility(float2 pixel : VPOS) : COLOR0
{
    const float2 screenToClip = float2(2, -2);
    const float2 clipOrigin = float2(-1, 1);
    float2 receiverUV = (pixel + 0.5) * FrameDepth.xy;
    float w = ClipW(receiverUV);
    if (w <= 0) return 1;

    float3 start = ClipPosition(pixel, w);
    float3 ray = Light.xyz - start;
    float3 worldRay = float3(dot(ClipToWorld[0].xyz, ray), dot(ClipToWorld[1].xyz, ray), dot(ClipToWorld[2].xyz, ray));
    float distance = length(worldRay);
    // Keep the fixture and neighbouring receiver pixels clear, then fade the effect in over 12 units.
    float sourceFade = saturate((distance - 44.0) / 12.0);
    float reach = min(Contact.x, distance - 12.0);
    if (sourceFade <= 0 || reach <= Contact.w) return 1;
    ray /= distance;
    float3 normal = ReceiverNormal(pixel, receiverUV, start);
    bool hasPlane = dot(normal, normal) > 0.5;

    const int samples = 12;
    float stepSize = (reach - Contact.w) / samples;
    // Moves every frame while FSR accumulates frames, so FSR averages the steps out
    float phase = frac(52.982918 * frac(dot(pixel, float2(0.06711056, 0.00583715))) + ClipToWorld[0].w);
    float occlusion = 0;
    [loop]
    for (int i = 0; i < samples; ++i) {
        float t = Contact.w + (i + phase) * stepSize;
        float3 sample = start + t * ray;
        if (sample.z <= 0) break;
        float2 uv = (sample.xy / sample.z - clipOrigin) / screenToClip + 0.5 * FrameDepth.xy;
        if (any(uv <= 0) || any(uv >= 1)) break;

        float blockerW = ClipW(uv);
        float delta = sample.z - blockerW;
        float3 blocker = sample * (blockerW / sample.z);
        float planeDistance = dot(normal, blocker - start);
        if (blockerW > 0 && delta > 0.25 && delta < Contact.y && (!hasPlane || planeDistance > 0.35)) {
            float thicknessFade = saturate(min(delta - 0.25, Contact.y - delta) * 2);
            occlusion += thicknessFade * (1 - 0.65 * t / reach);
        }
    }
    // Several steps must agree for a full shadow: one step hitting by chance gave a hatched pattern on lit walls.
    // FSR averages the moving phase, so two are enough there; three without it.
    return 1 - Contact.z * saturate(occlusion * ClipToWorld[1].w) * sourceFade;
}
