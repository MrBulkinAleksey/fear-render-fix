// Sharpen-only FidelityFX CAS, adapted from FusionFix's Direct3D 9 pass.
// Copyright (c) 2020 Advanced Micro Devices, Inc.
// SPDX-License-Identifier: MIT

sampler2D Scene : register(s0);
float4 Params : register(c0); // inverse width, inverse height, negative peak, unused

float4 Tap(float2 uv, float2 offset)
{
    return tex2Dlod(Scene, float4(uv + offset * Params.xy, 0, 0));
}

float4 ApplyCAS(float2 uv : TEXCOORD0) : COLOR0
{
    float3 a = Tap(uv, float2(-1, -1)).rgb;
    float3 b = Tap(uv, float2( 0, -1)).rgb;
    float3 c = Tap(uv, float2( 1, -1)).rgb;
    float3 d = Tap(uv, float2(-1,  0)).rgb;
    float4 e = Tap(uv, float2( 0,  0));
    float3 f = Tap(uv, float2( 1,  0)).rgb;
    float3 g = Tap(uv, float2(-1,  1)).rgb;
    float3 h = Tap(uv, float2( 0,  1)).rgb;
    float3 i = Tap(uv, float2( 1,  1)).rgb;

    float3 mn = min(min(min(d, e.rgb), min(f, b)), h);
    float3 mx = max(max(max(d, e.rgb), max(f, b)), h);
    mn += min(mn, min(min(a, c), min(g, i)));
    mx += max(mx, max(max(a, c), max(g, i)));

    float3 weight = sqrt(saturate(min(mn, 2 - mx) / max(mx, 1.0e-5))) * Params.z;
    float3 color = ((b + d + f + h) * weight + e.rgb) / (1 + 4 * weight);
    return float4(max(color, 0), e.a);
}
