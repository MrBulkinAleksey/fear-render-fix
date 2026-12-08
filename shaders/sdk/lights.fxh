#ifndef FEAR_SDK_LIGHTS_FXH
#define FEAR_SDK_LIGHTS_FXH

#include "basedefs.fxh"
#include "transforms.fxh"

// Point / Spot / Cube / Directional light parameters
shared float3 vObjectSpaceLightPos;
shared float4 vObjectLightColor;
shared float3 vSpecularColor;
shared float  fInvLightRadius;

// PointFill lights (up to 3 per pass)
#define NUM_POINT_FILL_LIGHTS 3
shared float3 vObjectSpaceFillLightPos[NUM_POINT_FILL_LIGHTS];
shared float  fInvFillLightRadius[NUM_POINT_FILL_LIGHTS];
shared float4 vObjectFillLightColor[NUM_POINT_FILL_LIGHTS];

// Cube projector
shared float3x4 mCubeProjector_LightTransform;
shared texture  tCubeProjector_LightMap;
SAMPLER_WRAP_NOMIP_SRGB( sCubeProjector_LightMapSampler, tCubeProjector_LightMap );

// Spot projector
shared float4   vSpotProjector_ClipNear;
shared float4x4 mSpotProjector_LightTransform;
shared texture  tSpotProjector_LightMap;
SAMPLER_CLAMP_NOMIP_SRGB( sSpotProjector_LightMapSampler, tSpotProjector_LightMap );

// Directional light
shared texture  tDirectional_Projection;
SAMPLER_CLAMP_NOMIP_SRGB( sDirectional_ProjectionSampler, tDirectional_Projection );

shared texture  tDirectional_Attenuation;
SAMPLER_CLAMP_LINEAR_NOMIP( sDirectional_AttenuationSampler, tDirectional_Attenuation );

shared texture  tDirectional_ClipMap;
SAMPLER_CLAMP_POINT_NOMIP( sDirectional_ClipMapSampler, tDirectional_ClipMap );

shared float4x4 mDirectional_ObjectToTex;
shared float3   vDirectional_Dir;
shared float    fDirectional_FarPlane;

#include "clipmap.fxh"

static const float FEAR_PI = 3.14159265;
static const float3 FEAR_MIN_AMBIENT = float3( 0.12, 0.13, 0.14 );

float3 DecodeSrgbApprox( float3 c ) {
    return pow( saturate( c ), 2.2 );
}

// Preserves HDR intensity (>1) while linearizing chromaticity; matches rt_trace.hlsl and engine light census.
// The optional anchor prevents D3DX preshader folding so vObjectLightColor stays in PS CTAB for the plugin.
float3 GetLinearLightColor( float3 c, float3 anchor ) {
    float3 raw = max( c, anchor * 1e-6 );
    float peak = max( raw.r, max( raw.g, raw.b ) );
    return peak * pow( saturate( raw / max( peak, 1e-5 ) ), 2.2 );
}

float3 GetLinearLightColor( float3 c ) {
    return GetLinearLightColor( c, 0.0 );
}

float3 GetNormalizedLightColor( float3 c, float3 anchor ) {
    float3 raw = max( c, anchor * 1e-6 );
    return raw / max( 1.0, max( raw.r, max( raw.g, raw.b ) ) );
}

float3 GetNormalizedLightColor( float3 c ) {
    return GetNormalizedLightColor( c, 0.0 );
}

float3 GetAmbLightColor() {
    return DecodeSrgbApprox( max( vObjectLightColor.rgb, FEAR_MIN_AMBIENT ) );
}

// Karis13 distance attenuation in metres (100 FEAR units = 1 m); matches rt_trace.hlsl LampBound.
float GetPunctualAttenuation( float3 toLight ) {
    float distSq = dot( toLight, toLight );
    if ( fInvLightRadius < 0.0001 ) {
        float normSq = saturate( distSq * fInvLightRadius * fInvLightRadius );
        float f = 1.0 - normSq;
        return f * f;
    }
    float dist = sqrt( max( distSq, 1e-6 ) );
    float norm = saturate( dist * fInvLightRadius );
    float n2 = norm * norm;
    float falloff = 1.0 - n2 * n2;
    float meters = dist * 0.01;
    return ( falloff * falloff ) / ( ( meters * meters + 2.0 ) * ( fInvLightRadius * 100.0 ) );
}

// PointFill attenuation ((1 - x) / (1 + x))^2 where x = (d / r)^2; matches rt_trace.hlsl LampRadiance.
float GetFillAttenuation( float3 toLight, float invRadius ) {
    float x = saturate( dot( toLight, toLight ) * invRadius * invRadius );
    float f = ( 1.0 - x ) / ( 1.0 + x );
    return f * f;
}

float4 GetSpotProjectorTexCoord( float3 objPos ) {
    return mul( mSpotProjector_LightTransform, float4( objPos, 1.0 ) );
}

float3 GetCubeProjectorTexCoord( float3 objPos ) {
    return mul( mCubeProjector_LightTransform, float4( objPos, 1.0 ) ).xyz;
}

float3 GetSpotProjLightColor( float4 projCoord, float3 toLight ) {
    float3 proj = tex2Dproj( sSpotProjector_LightMapSampler, projCoord ).rgb;
    return GetLinearLightColor( vObjectLightColor.rgb, proj ) * proj * GetPunctualAttenuation( toLight );
}

float GetSpotProjectorClipResult( float2 clipCoord, float4 projCoord ) {
    float2 uv = projCoord.xy / max( projCoord.w, 1e-4 );
    float inBounds = ( uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0 && projCoord.w > 1e-4 ) ? 1.0 : 0.0;
    return GetClipResult( clipCoord ) * inBounds;
}

float3 GetCubeProjLightColor( float3 cubeCoord, float3 toLight ) {
    float3 proj = texCUBE( sCubeProjector_LightMapSampler, cubeCoord ).rgb;
    return GetLinearLightColor( vObjectLightColor.rgb, proj ) * proj * GetPunctualAttenuation( toLight );
}

float3 GetDirectionalLightColor( float3 dirTexCoord ) {
    float3 proj = tex2D( sDirectional_ProjectionSampler, dirTexCoord.xy ).rgb;
    float3 atten = tex2D( sDirectional_AttenuationSampler, float2( dirTexCoord.z, 0.5 ) ).rgb;
    float  clipVal = tex2D( sDirectional_ClipMapSampler, dirTexCoord.xy ).w;
    return GetLinearLightColor( vObjectLightColor.rgb, proj ) * proj * atten * clipVal;
}

#endif
