// Shared volumetric light slice shader template (supports VOL_DIR, VOL_SHADOW, VOL_NOISE).
// Renders soft, noise-modulated light shafts with smooth depth occlusion.

#ifndef FEAR_SDK_VOLSLICE_COMMON_FXH
#define FEAR_SDK_VOLSLICE_COMMON_FXH

shared float fTime;

// Smooth procedural 3D value noise for drifting dust/smoke inside light beams (no external volume texture needed).
float VolHash3( float3 p ) {
    p = frac( p * 0.3183099 + 0.1 );
    p *= 17.0;
    return frac( p.x * p.y * p.z * ( p.x + p.y + p.z ) );
}

float VolNoise3( float3 x ) {
    float3 i = floor( x );
    float3 f = frac( x );
    f = f * f * ( 3.0 - 2.0 * f );
    return lerp(
        lerp( lerp( VolHash3( i + float3( 0, 0, 0 ) ), VolHash3( i + float3( 1, 0, 0 ) ), f.x ),
              lerp( VolHash3( i + float3( 0, 1, 0 ) ), VolHash3( i + float3( 1, 1, 0 ) ), f.x ), f.y ),
        lerp( lerp( VolHash3( i + float3( 0, 0, 1 ) ), VolHash3( i + float3( 1, 0, 1 ) ), f.x ),
              lerp( VolHash3( i + float3( 0, 1, 1 ) ), VolHash3( i + float3( 1, 1, 1 ) ), f.x ), f.y ),
        f.z );
}

struct PSData_VolSlice {
    float4 P : POSITION;
    float4 L : TEXCOORD0;
    float4 C : TEXCOORD1;
};

PSData_VolSlice VolSlice_VS( MaterialVertex IN ) {
    PSData_VolSlice O;
    O.P = TransformToClipSpace( IN.Position );
    O.L = IN.LightPos;
    O.C = IN.Color;
    return O;
}

float4 VolSlice_PS( PSData_VolSlice IN ) : COLOR {
    #ifdef VOL_DIR
        float2 uv = IN.L.xy;
    #else
        float2 uv = IN.L.xy / max( IN.L.w, 1e-4 );
    #endif
    float intensity = tex2Dlod( sCookieMapSampler, float4( uv, 0.0, 0.0 ) ).w;

    #ifdef VOL_DIR
        intensity *= tex2Dlod( sAttenuationMapSampler, float4( IN.L.z, 0.5, 0.0, 0.0 ) ).w;
    #endif

    #ifdef VOL_NOISE
        float3 dustPos = float3( uv * 4.0, IN.L.z * 3.0 ) / max( fNoiseScale, 0.1 );
        float t = fTime * 0.18;
        float n1 = VolNoise3( dustPos + float3( t, t * 0.4, -t * 0.25 ) );
        float n2 = VolNoise3( dustPos * 2.1 + float3( -t * 0.6, t * 0.9, t * 0.3 ) );
        float dust = lerp( 1.0, 0.45 + 0.9 * ( n1 * 0.65 + n2 * 0.35 ), saturate( fNoiseIntensity ) );
        intensity *= dust;
    #endif

    #ifdef VOL_SHADOW
        float depth = DecodeDepth( tex2Dlod( sVLDepthMapSampler, float4( uv, 0.0, 0.0 ) ) ) / max( fScene_FarZ, 1.0 ) * fDepthScale;
        intensity *= ( depth >= IN.L.z ) ? 1.0 : 0.0;
    #endif

    #ifndef VOL_DIR
        float3 d = float3( uv - 0.5, IN.L.z );
        float distSq = saturate( dot( d, d ) * fDistanceAttenuationScale * fDistanceAttenuationScale );
        float atten = 1.0 - distSq;
        intensity *= atten * atten;
    #endif

    return saturate( IN.C * intensity );
}

technique Translucent {
    pass p0 {
        CullMode         = None;
        AlphaBlendEnable = True;
        SrcBlend         = One;
        DestBlend        = One;
        FogColor         = 0;
        VertexShader     = compile vs_3_0 VolSlice_VS();
        PixelShader      = compile ps_3_0 VolSlice_PS();
    }
}

#endif
