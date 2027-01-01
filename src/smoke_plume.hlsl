// One front-to-back integration over all particles from a steam emitter.
// Positions, extinction and the packed scene depth use game units (cm).
sampler2D SpriteMap : register(s0);
sampler2D SceneDepth : register(s1);
sampler3D Billows : register(s2);
sampler3D Medium : register(s3);
float4 DepthParams : register(c0);
float4 View : register(c1);
float4 Flow : register(c2);
float4 Eye : register(c3);       // camera relative to box minimum, near plane
float4 Extent : register(c4);    // box size, largest particle radius
float4 Origin : register(c5);    // box minimum in world space, smallest radius
float4 Lamp : register(c6);      // dominant incident direction
float4 Tint : register(c7);      // linear particle colour, sprite centre U
float4 Drift : register(c8);     // flow along emitter, sprite centre V
float4 Axis : register(c9);      // box-relative position to distance along plume (0..1)

float Density(float3 uvw)
{
    return tex3Dlod(Medium, float4(uvw, 0)).a * 0.125;
}

// Increasing sample intervals approximate the column between the point
// and the illuminated surface. Empty border voxels terminate the column.
float Transmission(float3 p, float3 direction, float radius)
{
    float3 offset = direction * (radius / Extent.xyz);
    float tau = 0.26 * Density(p + offset * 0.13)
              + 0.48 * Density(p + offset * 0.50)
              + 0.84 * Density(p + offset * 1.16);
    return exp2(-1.442695 * radius * tau);
}

float4 SmokePlume(float2 pixel : VPOS, float3 ray : TEXCOORD0, out float hardwareZ : DEPTH) : COLOR0
{
    // Slab intersections in clip W. The same ray multiplied by W gives
    // the world offset from the eye, even off axis and during zoom.
    float3 inv = (2.0 * step(0.0, ray) - 1.0) / max(abs(ray), 0.00001);
    float3 a = -Eye.xyz * inv;
    float3 b = (Extent.xyz - Eye.xyz) * inv;
    float3 entry = min(a, b), exitPoint = max(a, b);
    float start = max(Eye.w, max(entry.x, max(entry.y, entry.z)));
    float finish = min(exitPoint.x, min(exitPoint.y, exitPoint.z));
    float2 uv = (pixel + 0.5) * DepthParams.xy;
    float3 packedZ = tex2Dlod(SceneDepth, float4(uv, 0, 0)).rgb;
    float z = dot(packedZ, float3(1, 1.0/256, 1.0/65536)) * (255.0/256.0) * DepthParams.z;
    if (z > 0) finish = min(finish, (z - DepthParams.w) / View.w);
    clip(finish - start - 0.001);

    float3 sprite = tex2Dlod(SpriteMap, float4(Tint.w, Drift.w, 0, 0)).rgb;
    float3 albedo = sprite * Tint.rgb;
    if (Flow.w < 0.5) albedo *= sprite;
    float3 dir = normalize(ray);
    float phase = 0.85 + 1.2 * pow(saturate(dot(Lamp.xyz, dir)), 3.0);
    float delta = (finish - start) / 32.0;
    float ds = delta * length(ray);
    float transmittance = 1.0;
    float3 scatter = 0.0;
    float first = finish;
    [loop] for (int i = 0; i < 32; ++i)
    {
        float w = start + (i + 0.5) * delta;
        float3 p = Eye.xyz + ray * w;
        float progress = saturate(dot(Axis.xyz, p) + Axis.w);
        float radius = lerp(Origin.w, Extent.w, progress);
        float3 q = (Origin.xyz + p) / 144.0 + Drift.xyz;
        float2 swirl = tex3Dlod(Billows, float4(q + Flow.xyz, 0)).rg - 0.5;
        float3 warp = float3(swirl.x, swirl.y, swirl.x - swirl.y);
        float3 samplePos = (p + min(radius, 45.0) * (0.38 * saturate(5.0 * progress)) * warp) / Extent.xyz;
        float4 medium = tex3Dlod(Medium, float4(samplePos, 0));
        [branch] if (medium.a > 0.0005)
        {
            float2 n = tex3Dlod(Billows, float4(q + 0.21 * warp, 0)).rg;
            float detail = tex3Dlod(Billows, float4(q * 3.0 + 0.55 * warp - Flow.xyz, 0)).r;
            float body = smoothstep(0.29, 0.70, dot(n,float2(0.55,0.2)) + 0.25 * detail);
            float sigma = medium.a * 0.125 * lerp(0.95, 0.12 + 1.72 * body, saturate(6.0 * progress));
            float opacity = 1.0 - exp2(-1.442695 * ds * sigma);

            // A broad overhead component keeps the upper and lower surfaces
            // distinct even in the spaces between local light cones.
            float sky = Transmission(samplePos, float3(0,1,0), radius);
            float lamp = Transmission(samplePos, Lamp.xyz, radius);
            float3 light = 0.24 + 1.06 * sky + 2.0 * medium.rgb * phase * lamp;
            scatter += light * (transmittance * opacity);
            transmittance *= 1.0 - opacity;
            if (transmittance < 0.995) first = min(first,w);
            if (transmittance < 0.008) break;
        }
    }
    // Preserve the hardware depth test for foreground draws absent from
    // the packed scene texture. The particle pass never writes depth.
    hardwareZ = saturate(View.w + DepthParams.w / max(first, 0.001));
    float alpha = 1.0 - transmittance;
    clip(alpha - 0.001);
    float3 rgb = albedo * scatter / max(alpha, 0.001);
    return float4(Flow.w > 0.5 ? rgb : sqrt(max(rgb, 0.0)), alpha);
}
