#ifndef FEAR_SDK_LIGHTING_FXH
#define FEAR_SDK_LIGHTING_FXH

#include "lights.fxh"
#include "skeletal.fxh"

// Native G-buffer MRT output for opaque Ambient passes.
// When the plugin binds RT 1..3, normals, albedo and specular are written directly without bytecode patching.
struct AmbientMRT {
    float4 Color    : COLOR0;
    float4 Normal   : COLOR1;
    float4 Albedo   : COLOR2;
    float4 Specular : COLOR3;
};

// Matches src/scene_radiance.hlsli MaterialRoughness.
float MaterialRoughness( float3 specular, float gloss ) {
    float fromGloss = lerp( 0.94, 0.10, saturate( gloss ) );
    float fromLevel = lerp( 0.94, 0.10, saturate( max( specular.r, max( specular.g, specular.b ) ) * 2.0 ) );
    return max( fromGloss, fromLevel );
}

// F.E.A.R. binds a white placeholder (1,1,1,1) to materials without a real specular map.
float4 SanitizeSpecular( float4 specTex ) {
    bool isPlaceholder = max( specTex.r, max( specTex.g, specTex.b ) ) >= 0.9 && specTex.a >= 0.98;
    return isPlaceholder ? float4( 0.2, 0.2, 0.2, 0.15 ) : specTex;
}

// Direct-light GGX F0 and roughness: balanced between crisp metal/weapon highlights and matte walls/ceilings.
float3 DirectSpecularF0( float3 specLevel ) {
    return min( specLevel * specLevel * 0.75, 0.70 );
}

float DirectRoughness( float3 specular, float gloss, float maxPower ) {
    float expVal = max( maxPower * saturate( gloss ), 1.0 );
    float fromPower = clamp( rsqrt( expVal * 0.5 + 1.0 ), 0.10, 0.90 );
    float peak = max( specular.r, max( specular.g, specular.b ) );
    float fromLevel = lerp( 0.88, 0.16, saturate( peak * 2.0 ) );
    return max( fromPower, fromLevel );
}

// GGX microfacet specular with height-correlated Smith visibility and Schlick Fresnel.
// Branchless so fxc emits a single unconditional oC0 write at the end (required by contact_shadows::Link).
float3 EvaluateGGXSpecular( float3 N, float3 V, float3 L, float3 F0, float roughness ) {
    float NdotL = saturate( dot( N, L ) );
    float NdotV = saturate( dot( N, V ) );
    float3 H = normalize( L + V + 1e-6 );
    float NdotH = saturate( dot( N, H ) );
    float VdotH = saturate( dot( V, H ) );
    float a = max( roughness * roughness, 0.002 );
    float a2 = a * a;
    float q = NdotH * NdotH * ( a2 - 1.0 ) + 1.0;
    float D = a2 / ( FEAR_PI * q * q );
    float denom = max( NdotL * sqrt( NdotV * NdotV * ( 1.0 - a2 ) + a2 ) +
                       NdotV * sqrt( NdotL * NdotL * ( 1.0 - a2 ) + a2 ), 1e-5 );
    float Vis = 0.5 / denom;
    float3 F = F0 + ( 1.0 - F0 ) * pow( 1.0 - VdotH, 5.0 );
    float valid = ( NdotL > 0.0 && NdotV > 0.0 ) ? 1.0 : 0.0;
    return min( D * Vis, 64.0 ) * F * valid;
}

// Unified direct punctual lighting: matches rt_trace.hlsl LampRadiance.
float3 EvaluateDirectLight( float3 N, float3 V, float3 L, float3 lightColor, float3 albedo, float4 specTex, float maxPower ) {
    float NdotL = saturate( dot( N, L ) );
    float3 F0 = DirectSpecularF0( specTex.rgb );
    float roughness = DirectRoughness( specTex.rgb, specTex.a, maxPower );
    float3 diff = albedo * ( 1.0 / FEAR_PI );
    float3 spec = EvaluateGGXSpecular( N, V, L, F0, roughness );
    float3 light = lightColor * NdotL;
    // Hue-preserving soft rolloff on direct specular so bright nearby point lamps do not clip into huge flat white
    // ovals on glossy walls/panels and overpower the actual DXR fixture reflection.
    float3 specLight = spec * light * 0.55;
    float specPeak = max( specLight.r, max( specLight.g, specLight.b ) );
    specLight /= ( 1.0 + specPeak * 0.90 );
    return diff * light + specLight;
}

float3 EvaluateDirectLight( float3 N, float3 V, float3 L, float3 lightColor, float3 albedo, float4 specTex ) {
    return EvaluateDirectLight( N, V, L, lightColor, albedo, specTex, 64.0 );
}

// Unified diffuse-only direct light (for matte/diffuse materials without specular maps).
float3 EvaluateDirectDiffuse( float3 N, float3 L, float3 lightColor, float3 albedo ) {
    float NdotL = saturate( dot( N, L ) );
    return albedo * ( lightColor * ( NdotL / FEAR_PI ) );
}

// Unified PointFill pass (3 wrapped diffuse fill lights + soft GGX sheen): matches rt_trace.hlsl LampRadiance.
float3 EvaluatePointFillLight( float3 N, float3 V, float3 toLight0, float3 toLight1, float3 toLight2, float3 albedo, float4 specTex ) {
    float3 F0 = DirectSpecularF0( specTex.rgb );
    float rough = max( DirectRoughness( specTex.rgb, specTex.a, 64.0 ), 0.22 );
    float3 diffSum = 0.0;
    float3 specSum = 0.0;
    {
        float3 dir = normalize( toLight0 + 1e-6 );
        float atten = GetFillAttenuation( toLight0, fInvFillLightRadius[0] );
        float wrap = saturate( dot( N, dir ) * 0.5 + 0.5 );
        float3 col = GetNormalizedLightColor( vObjectFillLightColor[0].rgb, albedo ) * atten;
        diffSum += col * ( wrap * wrap );
        specSum += col * EvaluateGGXSpecular( N, V, dir, F0, rough ) * saturate( dot( N, dir ) );
    }
    {
        float3 dir = normalize( toLight1 + 1e-6 );
        float atten = GetFillAttenuation( toLight1, fInvFillLightRadius[1] );
        float wrap = saturate( dot( N, dir ) * 0.5 + 0.5 );
        float3 col = GetNormalizedLightColor( vObjectFillLightColor[1].rgb, albedo ) * atten;
        diffSum += col * ( wrap * wrap );
        specSum += col * EvaluateGGXSpecular( N, V, dir, F0, rough ) * saturate( dot( N, dir ) );
    }
    {
        float3 dir = normalize( toLight2 + 1e-6 );
        float atten = GetFillAttenuation( toLight2, fInvFillLightRadius[2] );
        float wrap = saturate( dot( N, dir ) * 0.5 + 0.5 );
        float3 col = GetNormalizedLightColor( vObjectFillLightColor[2].rgb, albedo ) * atten;
        diffSum += col * ( wrap * wrap );
        specSum += col * EvaluateGGXSpecular( N, V, dir, F0, rough ) * saturate( dot( N, dir ) );
    }
    return diffSum * albedo + specSum * 0.20;
}

float3 EvaluatePointFillLight( float3 N, float3 toLight0, float3 toLight1, float3 toLight2, float3 albedo ) {
    return EvaluatePointFillLight( N, N, toLight0, toLight1, toLight2, albedo, float4( 0.0, 0.0, 0.0, 0.0 ) );
}

AmbientMRT MakeAmbientMRT( float3 albedo, float3 emissive, float3 wsNormal, float4 specTex ) {
    // Depend minimally on albedo so fxc keeps vObjectLightColor in the PS CTAB (not folded into a preshader)
    // and the plugin can read each object's ambient colour for off-screen RT lighting.
    float3 n = normalize( wsNormal );
    float hemi = lerp( 0.80, 1.35, saturate( n.y * 0.5 + 0.5 ) );
    float3 amb = DecodeSrgbApprox( max( vObjectLightColor.rgb, FEAR_MIN_AMBIENT + saturate( albedo ) * 1e-6 ) ) * hemi;
    AmbientMRT o;
    o.Color    = float4( albedo * amb + emissive * 1.15, 1.0 );
    o.Normal   = float4( UnitVectorToColor( n ), 1.0 );
    o.Albedo   = float4( albedo, GBUFFER_SURFACE_MARK );
    o.Specular = specTex;
    return o;
}

// Transform tangent-space normal map sample to world space using interpolated T, B, N.
float3 SampleWorldNormal( sampler2D normalMap, float2 uv, float3 T, float3 B, float3 N ) {
    float3 tn = ColorToUnitVector( tex2D( normalMap, uv ).xyz );
    return normalize( T * tn.x + B * tn.y + N * tn.z );
}

float3 SampleWorldNormalGrad( sampler2D normalMap, float2 uv, float2 dx, float2 dy, float3 T, float3 B, float3 N ) {
    float3 tn = ColorToUnitVector( tex2Dgrad( normalMap, uv, dx, dy ).xyz );
    return normalize( T * tn.x + B * tn.y + N * tn.z );
}

// 4-step iterative parallax offset using normal map alpha height.
float2 GetParallaxOffset( sampler2D normalMap, float2 uv, float3 tsView, float2 aspect, float bumpScale, float2 dx, float2 dy ) {
    float3 V = normalize( tsView );
    float2 dir = V.xy * aspect * bumpScale;
    float h = tex2Dgrad( normalMap, uv, dx, dy ).w;
    h = 0.5 * ( tex2Dgrad( normalMap, uv + dir * h, dx, dy ).w + h );
    h = 0.5 * ( tex2Dgrad( normalMap, uv + dir * h, dx, dy ).w + h );
    h = 0.5 * ( tex2Dgrad( normalMap, uv + dir * h, dx, dy ).w + h );
    return dir * h;
}

// Soft 4-step height-field self-shadowing along tangent-space light vector.
float GetReliefShadow( sampler2D normalMap, float2 uv, float3 tsLight, float bumpScale, float2 dx, float2 dy ) {
    float3 L = normalize( tsLight );
    if ( L.z <= 0.02 || abs( bumpScale ) < 1e-4 ) return 1.0;
    float invert = ( bumpScale < 0.0 ) ? 1.0 : 0.0;
    float2 stepUv = L.xy * ( abs( bumpScale ) * 0.08 / max( L.z, 0.15 ) );
    float h0 = abs( invert - tex2Dgrad( normalMap, uv, dx, dy ).w );
    float occ = 0.0;
    occ = max( occ, ( abs( invert - tex2Dgrad( normalMap, uv + stepUv * 0.25, dx, dy ).w ) - h0 - 0.05 ) * 2.0 );
    occ = max( occ, ( abs( invert - tex2Dgrad( normalMap, uv + stepUv * 0.50, dx, dy ).w ) - h0 - 0.10 ) * 1.5 );
    occ = max( occ, ( abs( invert - tex2Dgrad( normalMap, uv + stepUv * 0.75, dx, dy ).w ) - h0 - 0.15 ) * 1.2 );
    occ = max( occ, ( abs( invert - tex2Dgrad( normalMap, uv + stepUv * 1.00, dx, dy ).w ) - h0 - 0.20 ) * 1.0 );
    return saturate( 1.0 - occ );
}

#endif
