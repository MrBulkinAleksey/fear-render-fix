// One front-to-back integration over all particles from a steam emitter.
// Positions, extinction and the packed scene depth use game units (cm).
float4 SmokeProfile : register(c10); // edge width, density, phase gain
sampler2D SpriteMap : register(s0);
sampler2D SceneDepth : register(s1);
sampler3D Billows : register(s2);
#ifdef PLUME_ATLAS
sampler2D Atlas : register(s3);
float4 AtlasVoxel(float3 uvw)
{
    float3 cell = clamp(uvw*32.0-0.5,0.0,31.0);
    float z = floor(cell.z);
    float2 xy = (cell.xy+0.5)/32.0;
    float2 a = float2(frac(z/8.0)*8.0,floor(z/8.0));
    float nextZ = min(z+1.0,31.0);
    float2 b = float2(frac(nextZ/8.0)*8.0,floor(nextZ/8.0));
    return lerp(tex2Dlod(Atlas,float4((xy+a)/float2(8,4),0,0)),
                tex2Dlod(Atlas,float4((xy+b)/float2(8,4),0,0)),frac(cell.z));
}
#else
sampler3D Medium : register(s3);
#endif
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

float3 PlumeLighting(float sky,float lamp,float3 incident,float3 dir)
{
    float cosine = saturate(dot(Lamp.xyz,dir));
    float phase = 0.85 + 1.2*SmokeProfile.z*cosine*cosine*cosine;
    return 0.24 + 1.06*sky + incident*phase*lamp;
}

float Density(float3 uvw)
{
#ifdef PLUME_ATLAS
    return saturate(AtlasVoxel(uvw).a * 8.0) * 0.125;
#else
    return tex3Dlod(Medium, float4(uvw, 0)).a * 0.125;
#endif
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

#ifdef PLUME_ATLAS
float4 SmokeHalf(float2 pixel : VPOS, float3 ray : TEXCOORD0, out float4 guide : COLOR1) : COLOR0
#else
float4 SmokePlume(float2 pixel : VPOS, float3 ray : TEXCOORD0, out float hardwareZ : DEPTH) : COLOR0
#endif
{
    // Slab intersections in clip W. The same ray multiplied by W gives
    // the world offset from the eye, even off axis and during zoom.
    float3 inv = (2.0 * step(0.0, ray) - 1.0) / max(abs(ray), 0.00001);
    float3 a = -Eye.xyz * inv;
    float3 b = (Extent.xyz - Eye.xyz) * inv;
    float3 entry = min(a, b), exitPoint = max(a, b);
    float start = max(Eye.w, max(entry.x, max(entry.y, entry.z)));
    float finish = min(exitPoint.x, min(exitPoint.y, exitPoint.z));
#ifdef PLUME_ATLAS
    float2 uv = (pixel+0.5)*2.0*DepthParams.xy;
#else
    float2 uv = (pixel + 0.5) * DepthParams.xy;
#endif
    float3 packedZ = tex2Dlod(SceneDepth, float4(uv, 0, 0)).rgb;
    float z = dot(packedZ, float3(1, 1.0/256, 1.0/65536)) * (255.0/256.0) * DepthParams.z;
    if (z > 0) finish = min(finish, (z - DepthParams.w) / View.w);
    clip(finish - start - 0.001);

    float3 sprite = tex2Dlod(SpriteMap, float4(Tint.w, Drift.w, 0, 0)).rgb;
    float3 albedo = sprite * Tint.rgb;
    if (Flow.w < 0.5) albedo *= sprite;
    float3 dir = normalize(ray);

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
#ifdef PLUME_ATLAS
        float4 medium = AtlasVoxel(samplePos);
#else
        float4 medium = tex3Dlod(Medium, float4(samplePos, 0));
#endif
        [branch] if (medium.a > 0.0005)
        {
            float2 n = tex3Dlod(Billows, float4(q + 0.21 * warp, 0)).rg;
            float detail = tex3Dlod(Billows, float4(q * 3.0 + 0.55 * warp - Flow.xyz, 0)).r;
            float body = smoothstep(0.29, 0.70, dot(n,float2(0.55,0.2)) + 0.25 * detail);
            float sigma = medium.a * SmokeProfile.y * 0.125 * lerp(0.95, 0.12 + 1.72 * body, saturate(6.0 * progress));
            float opacity = 1.0 - exp2(-1.442695 * ds * sigma);

            // A broad overhead component keeps the upper and lower surfaces
            // distinct even in the spaces between local light cones.
#ifdef PLUME_ATLAS
            float3 light = medium.rgb;
#else
            float sky = Transmission(samplePos, float3(0,1,0), radius);
            float lamp = Transmission(samplePos, Lamp.xyz, radius);
            float3 light = PlumeLighting(sky,lamp,2.0*medium.rgb,dir);
#endif
            scatter += light * (transmittance * opacity);
            transmittance *= 1.0 - opacity;
            if (transmittance < 0.995) first = min(first,w);
            if (transmittance < 0.008) break;
        }
    }
    // Preserve the hardware depth test for foreground draws absent from
    // the packed scene texture. The particle pass never writes depth.
#ifdef PLUME_ATLAS
    guide = float4(first,z,0,1);
#else
    hardwareZ = saturate(View.w + DepthParams.w / max(first, 0.001));
#endif
    float alpha = 1.0 - transmittance;
    clip(alpha - 0.001);
    float3 rgb = albedo * scatter / max(alpha, 0.001);
    return float4(Flow.w > 0.5 ? rgb : sqrt(max(rgb, 0.0)), alpha);
}
