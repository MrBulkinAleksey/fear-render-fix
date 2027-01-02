// One finite cloud per native billboard. Keep the animated atlas and vertex
// fade as the envelope. Sample the interior in world space before upscaling.
float4 SmokeProfile : register(c10); // edge width, density, phase gain
sampler2D SpriteMap : register(s0);
sampler2D SceneDepth : register(s1);
sampler3D Billows : register(s2);
float4 DepthParams : register(c0); // inverse dimensions, depth scale, clip intercept
float4 View : register(c1);        // forward and clip Z slope
float4 Flow : register(c2);        // periodic wind offset, linear output

float Billow(float3 uvw)
{
    float2 n = tex3Dlod(Billows, float4(uvw, 0)).rg;
    return dot(n, float2(0.75, 0.25));
}

float4 VolumetricSmoke(float2 pixel : VPOS, float4 tint : COLOR0,
    float4 atlas : TEXCOORD0, float4 volume : TEXCOORD1, float4 lighting : TEXCOORD2,
    float4 source : TEXCOORD3) : COLOR0
{
    float4 sprite = tex2D(SpriteMap, atlas.xy);
    float opacity = saturate(sprite.a * tint.a);
    float chord = sqrt(saturate(1.0 - dot(atlas.zw, atlas.zw)));
    clip(opacity * chord - 0.001);

    float2 uv = (pixel + 0.5) * DepthParams.xy;
    float3 packedZ = tex2Dlod(SceneDepth, float4(uv, 0, 0)).rgb;
    float z = dot(packedZ, float3(1, 1.0/256, 1.0/65536)) * (255.0/256.0) * DepthParams.z;
    float radius = volume.w;
    float gap = z > 0.0 ? (z - DepthParams.w) / View.w - source.w : radius;
    float front = -min(radius * chord, source.w);
    float back = min(radius * chord, gap);
    // Keep the remaining front half from popping at the hardware depth test.
    float soft = saturate(gap / max(1.0, SmokeProfile.x * radius));
    float stepLength = max(0.0, back - front) * 0.25;
    // Keep a common density envelope across overlapping layers. Integrating
    // only fine noise through dozens of puffs washes out the whole jet.
    float3 anchor = volume.xyz / 192.0 + Flow.xyz;
    float2 warp = tex3Dlod(Billows, float4(anchor * 2.0 - Flow.zxy, 0)).rg - 0.5;
    float3 coord = anchor + 0.19 * float3(warp.x, warp.y, warp.x - warp.y);
    float coarse = Billow(coord);
    float fine = Billow(coord * 3.0 - Flow.xyz);
    float body = smoothstep(0.31, 0.68, lerp(fine, coarse, 0.4 + 0.35 * saturate(radius / 35.0)));
    // Avoid gaps at the base of a narrow jet.
    float column = 1.0 + (body - 0.5) * lerp(0.55, 1.8, smoothstep(3.0, 15.0, radius));
    // Variation in exposure to light from above also shapes steam outside
    // local lamp cones. Keep the colour tied to the game's sprite.
    float overhead = Billow(coord + float3(0, 0.075, 0));
    float ambient = 0.92 + clamp(1.7 * (coarse - overhead), -0.36, 0.48) - 0.18 * body;
    float3 towardLamp = source.xyz;
    float alignment = dot(towardLamp, View.xyz);
    float phase = 1.1 + 0.85 * SmokeProfile.z * saturate(alignment);
    float extinction = -log2(max(1.0 - opacity, 0.005)) * column * SmokeProfile.y;
    float transmittance = 1.0;
    float3 scattered = 0.0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float depth = front + (i + 0.5) * stepLength;
        float3 p = coord + View.xyz * (depth / 192.0);
        float sampleDensity = Billow(p);
        float density = 0.12 + 0.8 * smoothstep(0.24, 0.75, sampleDensity);
        float passThrough = exp2(-extinction * density * stepLength / radius);
        // Ray/sphere exit distance in radii. lighting.w carries the in-plane
        // projection, so side lighting reaches the near rim before the core.
        float h = depth / radius;
        float along = lighting.w + h * alignment;
        float path = sqrt(max(0.0, chord * chord - h * h + along * along)) - along;
        float ahead = Billow(p + towardLamp * (min(0.5 * path * radius, 16.0) / 192.0));
        float exposure = clamp(1.0 + 2.8 * (sampleDensity - ahead), 0.35, 1.8);
        float shadow = exp2(-path * (0.55 + extinction) * ahead);
        float3 incident = ambient + lighting.rgb * (phase * exposure * shadow);
        scattered += transmittance * (1.0 - passThrough) * incident;
        transmittance *= passThrough;
    }
    float alpha = 1.0 - transmittance;
    float3 light = scattered / max(alpha, 0.0001);
    float3 rgb = sprite.rgb * tint.rgb;
    rgb *= Flow.w > 0.5 ? tint.rgb * light : sqrt(max(light, 0.0));
    return float4(rgb, alpha * soft);
}
