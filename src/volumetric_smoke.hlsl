// One finite cloud per native billboard. Keep the animated atlas and vertex
// fade as the envelope. Sample the interior in world space before upscaling.
sampler2D SpriteMap : register(s0);
sampler2D SceneDepth : register(s1);
sampler3D Billows : register(s2);
float4 DepthParams : register(c0); // inverse dimensions, depth scale, clip intercept
float4 View : register(c1);        // forward and clip Z slope
float4 Flow : register(c2);        // periodic wind offset, linear output

float Density(float3 uvw)
{
    float2 n = tex3Dlod(Billows, float4(uvw, 0)).rg;
    return saturate(0.52 + 1.65 * (n.x - 0.5) + 0.7 * (n.y - 0.5));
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
    float soft = saturate(gap / max(1.0, 0.3 * radius));
    float stepLength = max(0.0, back - front) * 0.25;
    float3 anchor = volume.xyz / 155.0 + Flow.xyz;
    float3 warp = tex3Dlod(Billows, float4(anchor + Flow.xyz, 0)).rgr - 0.5;
    float3 coord = anchor + 0.13 * warp;
    float3 towardLamp = source.xyz;
    float phase = 0.85 + 0.45 * saturate(dot(towardLamp, View.xyz));
    float extinction = -log2(max(1.0 - opacity, 0.005));
    float transmittance = 1.0;
    float3 scattered = 0.0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float depth = front + (i + 0.5) * stepLength;
        float3 p = coord + View.xyz * (depth / 155.0);
        float density = Density(p);
        float passThrough = exp2(-extinction * density * stepLength / radius);
        // Approximate optical depth between this sample and the lamp-facing
        // edge of the volume. A dense core transmits less than a wispy rim.
        float path = saturate(0.5 - 0.5 * (depth / radius) * dot(towardLamp, View.xyz));
        float shadow = exp2(-2.2 * extinction * path * Density(p + towardLamp * (radius * path / 155.0)));
        float3 incident = 0.65 + lighting.rgb * (phase * shadow);
        scattered += transmittance * (1.0 - passThrough) * incident;
        transmittance *= passThrough;
    }
    float alpha = 1.0 - transmittance;
    float3 light = scattered / max(alpha, 0.0001);
    float3 rgb = sprite.rgb * tint.rgb;
    rgb *= Flow.w > 0.5 ? tint.rgb * light : sqrt(max(light, 0.0));
    return float4(rgb, alpha * soft);
}
