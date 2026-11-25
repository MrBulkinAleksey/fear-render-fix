// Screen-space diffuse bounce for the lit LDR scene in three passes:
//   IndirectTrace    half resolution: taps on nearby geometry around the pixel's hemisphere, with a depth test along
//                    their path; the pattern turns every frame
//   IndirectTemporal half resolution: this frame's trace blended into the reprojected history (camera, or a moving
//                    object's own motion where the depth pass wrote it), rejected where the depth does not match
//   IndirectLight    full resolution: the history upsampled with depth weights, added to the scene
sampler2D Scene : register(s0);    // the scene before this pass
sampler2D Depth : register(s1);    // Sikkmod's packed depth
sampler2D Trace : register(s2);    // this frame's half-resolution trace: bounce, view depth
sampler2D History : register(s3);  // accumulated bounce, view depth
sampler2D Motion : register(s4);   // object_motion.hlsl's encoding, when Movement.x is set
float4 Frame : register(c0);       // inverse render size, packed Z scale, Z intercept
float4 Project : register(c1);     // reciprocal projection scale X/Y, projection center X/Y
float4 Settings : register(c2);    // clip Z slope, intensity, radius, max view distance
float4 Temporal : register(c3);    // frame's pattern turn (0-1), history valid, inverse half size
float4 Reproject[4] : register(c4); // previous clip position from this frame's clip position
float4 Movement : register(c8);    // object motion present, render size, blend of a new frame

float ViewZ(float2 uv)
{
    float z = dot(tex2Dlod(Depth, float4(uv, 0, 0)).rgb, float3(1, 1.0 / 256, 1.0 / 65536)) * Frame.z;
    return z > 0 ? (z - Frame.w) / Settings.x : 0;
}

float3 ViewPosition(float2 uv, float z)
{
    float2 ndc = (uv - 0.5 * Frame.xy) * float2(2, -2) + float2(-1, 1);
    return float3((ndc - Project.zw) * Project.xy * z, z);
}

float2 ViewUV(float3 p)
{
    float2 ndc = p.xy / (p.z * Project.xy) + Project.zw;
    return ndc * float2(0.5, -0.5) + 0.5 + 0.5 * Frame.xy;
}

float3 ReceiverNormal(float2 uv, float3 p)
{
    float2 x = float2(Frame.x, 0);
    float2 y = float2(0, Frame.y);
    float l = ViewZ(uv - x), r = ViewZ(uv + x);
    float u = ViewZ(uv - y), d = ViewZ(uv + y);
    bool left = abs(l - p.z) < abs(r - p.z);
    bool up = abs(u - p.z) < abs(d - p.z);
    float zx = left ? l : r, zy = up ? u : d;
    if (min(zx, zy) <= 0) return 0;
    float3 dx = ViewPosition(left ? uv - x : uv + x, zx) - p;
    float3 dy = ViewPosition(up ? uv - y : uv + y, zy) - p;
    float3 n = cross(dx, dy);
    n *= rsqrt(max(dot(n, n), 1.0e-6));
    return dot(n, p) > 0 ? -n : n;
}

// The full-resolution pixel a half-resolution one stands for: the top left of its 2x2 block
float2 FullUV(float2 halfUV)
{
    return halfUV - 0.5 * Frame.xy;
}

float4 IndirectTrace(float2 halfUV : TEXCOORD0, float2 pixel : VPOS) : COLOR0
{
    float2 uv = FullUV(halfUV);
    float z = ViewZ(uv);
    if (z <= 0 || z >= Settings.w) return 0;
    float3 p = ViewPosition(uv, z);
    float3 n = ReceiverNormal(uv, p);
    if (dot(n, n) < 0.5) return float4(0, 0, 0, z);

    float radius = Settings.z;
    float2 screenRadius = min(radius * 0.5 / (Project.xy * z), 0.12);
    // Interleaved gradient noise of the pixel, moved along the frame's golden-ratio step
    float noise = frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))) + Temporal.x);
    float angle = noise * 6.2831853;
    float2 direction = float2(cos(angle), sin(angle));
    float3 bounce = 0;
    [loop]
    for (int i = 0; i < 16; ++i) {
        // Four rings out to the radius, 0.6 of a turn between taps
        float ring = (fmod(i, 4) + 0.5 + 0.5 * noise) * 0.25;
        float2 tap = uv + direction * screenRadius * ring;
        direction = float2(direction.x * -0.809017 - direction.y * 0.5877853, direction.x * 0.5877853 + direction.y * -0.809017);
        if (any(tap <= 0) || any(tap >= 1)) continue;
        float farZ = ViewZ(tap);
        if (farZ <= 0) continue;
        float3 q = ViewPosition(tap, farZ);
        float3 d = q - p;
        float dist2 = dot(d, d);
        if (dist2 < 16 || dist2 >= radius * radius) continue;
        float cosine = saturate((dot(n, d) * rsqrt(dist2) - 0.07) * 1.08);
        if (cosine <= 0) continue;

        // Something nearer than the path at its quarter or middle hides the tap
        float3 quarter = lerp(p, q, 0.35);
        float3 mid = (p + q) * 0.5;
        float quarterDepth = ViewZ(ViewUV(quarter));
        float midDepth = ViewZ(ViewUV(mid));
        float slack = 4 + sqrt(dist2) * 0.08;
        if ((quarterDepth > 0 && quarterDepth < quarter.z - slack) || (midDepth > 0 && midDepth < mid.z - slack)) continue;

        float3 light = tex2Dlod(Scene, float4(tap, 0, 0)).rgb;
        float weight = cosine * (1 - dist2 / (radius * radius));
        bounce += light * light * weight;
    }
    return float4(bounce / 16, z);
}

float4 IndirectTemporal(float2 halfUV : TEXCOORD0) : COLOR0
{
    float4 current = tex2Dlod(Trace, float4(halfUV, 0, 0));
    float z = current.a;
    if (z <= 0 || Temporal.y <= 0) return current;

    // The current trace's neighbourhood bounds the history: little ghosting where the lighting changed
    float3 low = current.rgb, high = current.rgb;
    float2 offsets[4] = {float2(Temporal.z, 0), float2(-Temporal.z, 0), float2(0, Temporal.w), float2(0, -Temporal.w)};
    for (int i = 0; i < 4; ++i) {
        float3 neighbour = tex2Dlod(Trace, float4(halfUV + offsets[i], 0, 0)).rgb;
        low = min(low, neighbour);
        high = max(high, neighbour);
    }

    float2 uv = FullUV(halfUV);
    float2 ndc = (uv - 0.5 * Frame.xy) * float2(2, -2) + float2(-1, 1);
    float4 clip = float4(ndc * z, Settings.x * z + Frame.w, z);
    float4 old = float4(dot(Reproject[0], clip), dot(Reproject[1], clip), dot(Reproject[2], clip), dot(Reproject[3], clip));
    float2 previousUV = old.w > 1e-4 ? (old.xy / old.w) * float2(0.5, -0.5) + 0.5 + 0.5 * Frame.xy : -1;
    float expected = old.w;
    if (Movement.x > 0) {
        // A moving object's own motion: bytes (x high, x low, y high, y low) in 1/32 pixel from -1024
        float4 bytes = round(tex2Dlod(Motion, float4(uv, 0, 0)) * 255);
        if (dot(bytes, 1) > 0) {
            float2 moved = float2(bytes.r * 256 + bytes.g, bytes.b * 256 + bytes.a) / 32 - 1024;
            previousUV = uv + moved * Frame.xy;
            expected = z;
        }
    }
    float4 history = tex2Dlod(History, float4(previousUV + 0.5 * Frame.xy, 0, 0));
    bool inside = all(previousUV > 0) && all(previousUV < 1);
    bool sameSurface = history.a > 0 && abs(history.a - expected) < 0.06 * expected + 2;
    if (!inside || !sameSurface) return current;
    return float4(lerp(clamp(history.rgb, low, high), current.rgb, Movement.w), z);
}

float4 IndirectLight(float2 uv : TEXCOORD0) : COLOR0
{
    float4 base = tex2Dlod(Scene, float4(uv, 0, 0));
    float z = ViewZ(uv);
    if (z <= 0 || z >= Settings.w) return base;

    // The four nearest half-resolution texels, weighted by distance and by how close their depth is to this pixel's
    float2 halfSize = 1 / Temporal.zw;
    float2 position = (uv - 0.5 * Frame.xy) * halfSize;
    float2 corner = floor(position);
    float2 f = position - corner;
    float3 bounce = 0;
    float total = 0;
    for (int i = 0; i < 4; ++i) {
        float2 o = float2(i % 2, i / 2);
        float4 tap = tex2Dlod(History, float4((corner + o + 0.5) * Temporal.zw, 0, 0));
        float bilinear = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
        float weight = bilinear * (tap.a > 0 ? exp(-abs(tap.a - z) / (0.03 * z + 1)) : 0) + 1e-5;
        bounce += tap.rgb * weight;
        total += weight;
    }
    bounce /= total;

    float fade = saturate((Settings.w - z) / (0.25 * Settings.w));
    float3 receiver = sqrt(max(base.rgb, 0.025));
    float3 color = sqrt(saturate(base.rgb * base.rgb + min(bounce, 0.25) * receiver * Settings.y * fade));
    return float4(color, base.a);
}
