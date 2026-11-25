// Short screen-space diffuse bounce for the lit LDR scene. The original camera and packed
// depth put taps on nearby geometry. A depth test along their path rejects hidden samples.
sampler2D Scene : register(s0);
sampler2D Depth : register(s1);
float4 Frame : register(c0);      // inverse screen size, packed Z scale, Z intercept
float4 Project : register(c1);    // reciprocal projection scale X/Y, projection center X/Y
float4 Settings : register(c2);   // clip Z slope, intensity, radius, max view distance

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

float4 IndirectLight(float2 uv : TEXCOORD0) : COLOR0
{
    float4 base = tex2Dlod(Scene, float4(uv, 0, 0));
    float z = ViewZ(uv);
    if (z <= 0 || z >= Settings.w) return base;

    float3 p = ViewPosition(uv, z);
    float3 n = ReceiverNormal(uv, p);
    if (dot(n, n) < 0.5) return base;

    float radius = Settings.z;
    float2 screenRadius = min(radius * 0.5 / (Project.xy * z), 0.12);
    float3 bounce = 0;
    float2 direction = float2(1, 0);
    // Two interleaved rings, fixed in the screen so static scenes do not get independently random noise.
    [loop]
    for (int i = 0; i < 12; ++i) {
        float ring = frac(i * 0.5) == 0 ? 0.38 : 0.78;
        float2 tap = uv + direction * screenRadius * ring;
        direction = float2(direction.x * 0.8660254 - direction.y * 0.5, direction.x * 0.5 + direction.y * 0.8660254);
        if (any(tap <= 0) || any(tap >= 1)) continue;
        float farZ = ViewZ(tap);
        if (farZ <= 0) continue;
        float3 q = ViewPosition(tap, farZ);
        float3 d = q - p;
        float dist2 = dot(d, d);
        if (dist2 < 16 || dist2 >= radius * radius) continue;
        float cosine = saturate((dot(n, d) * rsqrt(dist2) - 0.07) * 1.08);
        if (cosine <= 0) continue;

        float3 mid = (p + q) * 0.5;
        float midpointDepth = ViewZ(ViewUV(mid));
        if (midpointDepth > 0 && midpointDepth < mid.z - 4 - sqrt(dist2) * 0.08) continue;

        float3 light = tex2Dlod(Scene, float4(tap, 0, 0)).rgb;
        float weight = cosine * (1 - dist2 / (radius * radius));
        bounce += light * light * weight;
    }

    float fade = saturate((Settings.w - z) / (0.25 * Settings.w));
    float3 receiver = sqrt(max(base.rgb, 0.025));
    float3 color = sqrt(saturate(base.rgb * base.rgb + min(bounce / 12, 0.25) * receiver * Settings.y * fade));
    return float4(color, base.a);
}
