// Local visibility, appended to the point light's own pixel shader.
sampler2D PackedDepth : register(s15);
float4 FrameDepth : register(c210);   // inverse render size, clip depth scale, clip Z intercept
float4 Light : register(c211);        // light clip X, Y, W, and the slope of clip Z from W
float4 ClipToWorld[3] : register(c212); // maps clip X/Y/W differences to game units; [0].w: the frame's noise turn,
                                        // [1].w: 1 / the steps that make a full shadow, [2].w: ContactVisibility: game
                                        // units next to the light left untraced (12; the flashlight's 48 leave the
                                        // arms and weapon in hand out, whose shadow the game casts)
float4 Contact : register(c215);      // ContactVisibility: length, thickness, strength, steps (12; up to 24 for the
                                      // flashlight's trace all the way to it); LampVisibility: see there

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
    const float offset = 1.25; // game units off the receiver
    float reach = min(Contact.x, distance - ClipToWorld[2].w);
    if (sourceFade <= 0 || reach <= offset) return 1;
    ray /= distance;
    float3 normal = ReceiverNormal(pixel, receiverUV, start);
    bool hasPlane = dot(normal, normal) > 0.5;

    float stepSize = (reach - offset) / Contact.w;
    // Moves every frame while FSR accumulates frames, so FSR averages the steps out
    float phase = frac(52.982918 * frac(dot(pixel, float2(0.06711056, 0.00583715))) + ClipToWorld[0].w);
    float occlusion = 0;
    [loop]
    for (int i = 0; i < 24; ++i) {
        if (i >= Contact.w) break;
        float t = offset + (i + phase) * stepSize;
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

sampler2D LampDepth : register(s14);

// Each lamp occupies a channel of the same 3x2 atlas. Faces are +X, -X, +Y, -Y, +Z, -Z.
float4 LampVisibility(float2 pixel : VPOS) : COLOR0
{
    float z = ClipW((pixel + 0.5) * FrameDepth.xy);
    if (z <= 0) return 1;
    float3 offset = ClipPosition(pixel, z) - Light.xyz;
    float3 ray = float3(dot(ClipToWorld[0].xyz, offset), dot(ClipToWorld[1].xyz, offset), dot(ClipToWorld[2].xyz, offset));
    float distance = length(ray);
    if (distance <= 44) return 1;
    // Not on the arms and weapon in hand, whose shadow the game casts (as the flashlight's 48 units leave them out):
    // they move with the eye, so while walking their pixels fell in atlas blocks the helper had not traced for this
    // frame (MarkShadows saw an earlier frame's arms), and the last trace there, maybe another lamp's, put black specks
    // on the hands. In from 64 units of the eye to 80 (the clip position is the offset from the eye)
    float3 viewPosition = ClipPosition(pixel, z);
    float3 fromEye = float3(dot(ClipToWorld[0].xyz, viewPosition), dot(ClipToWorld[1].xyz, viewPosition),
        dot(ClipToWorld[2].xyz, viewPosition));
    float eyeFade = saturate((length(fromEye) - 64.0) / 16.0);
    if (eyeFade <= 0) return 1;
    float3 axis = abs(ray);
    float face;
    float2 uv;
    if (axis.x >= max(axis.y, axis.z)) {
        face = ray.x > 0 ? 0 : 1;
        uv = float2(ray.x > 0 ? -ray.z : ray.z, -ray.y) / axis.x;
    } else if (axis.y >= axis.z) {
        face = ray.y > 0 ? 2 : 3;
        uv = float2(ray.x, ray.y > 0 ? ray.z : -ray.z) / axis.y;
    } else {
        face = ray.z > 0 ? 4 : 5;
        uv = float2(ray.z > 0 ? ray.x : -ray.x, -ray.y) / axis.z;
    }

    // Contact contains inverse radius, channel, face size and shadow strength for this patch.
    float side = Contact.z;
    float2 tile = float2(fmod(face, 3), floor(face / 3)) * side;
    float2 texel = (uv * 0.5 + 0.5) * side - 0.5;
    float2 corner = floor(texel), weight = frac(texel);
    float4 channel = 1 - step(0.5, abs(Contact.y - float4(0, 1, 2, 3)));
    float receiver = (distance - max(4.0, 0.008 * distance)) * Contact.x;
    float visible = 0;
    [unroll]
    for (int i = 0; i < 4; ++i) {
        float2 tap = float2(i % 2, i / 2);
        float2 at = tile + clamp(corner + tap, 0, side - 1) + 0.5;
        float4 depths = tex2Dlod(LampDepth, float4(at / (side * float2(3, 2)), 0, 0));
        float2 w = lerp(1 - weight, weight, tap);
        visible += w.x * w.y * step(receiver, dot(depths, channel));
    }
    return 1 - (1 - visible) * Contact.w * saturate((distance - 44.0) / 12.0) * eyeFade;
}
