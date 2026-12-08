// Shared screen-space refraction template for F.E.A.R. refract*.fx shaders.
// Variants via macros before including:
//   REFRACT_BLUR     - 5-tap frosted blur using fInnerRefractScale / fOuterRefractScale
//   REFRACT_THICK    - chromatic RGB separation using vChromaticSeparation (no vertex COLOR0)
//   REFRACT_ADDITIVE - additive blending (SrcAlpha / One)

#ifndef FEAR_SDK_REFRACT_COMMON_FXH
#define FEAR_SDK_REFRACT_COMMON_FXH

#include "basedefs.fxh"
#include "skeletal.fxh"
#include "transforms.fxh"
#include "lights.fxh"
#include "curframemap.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float3 Normal   : NORMAL;
    float3 Tangent  : TANGENT;
    float3 Binormal : BINORMAL;
    float2 TexCoord : TEXCOORD0;
    #ifndef REFRACT_THICK
        float4 Color : COLOR0;
    #endif
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Screen-space refractive translucent material." );

MIPARAM_SURFACEFLAGS;
#ifdef REFRACT_BLUR
    MIPARAM_FLOAT( fInnerRefractScale, 0.3,  "Refraction scale for center sample" );
    MIPARAM_FLOAT( fOuterRefractScale, 0.03, "Blur spread scale for outer samples" );
#elif defined( REFRACT_THICK )
    MIPARAM_FLOAT(  fRefractScale,        0.01,          "Refraction scale" );
    MIPARAM_VECTOR( vChromaticSeparation, 0.9, 0.95, 1.0, "Per-channel chromatic separation" );
#else
    MIPARAM_FLOAT( fRefractScale, 0.3, "Refraction scale" );
#endif
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true,  "Refraction tint and alpha mask" );
MIPARAM_TEXTURE( tNormalMap,  0, 1, "", false, "Normal map for refraction perturbation" );

SAMPLER_WRAP_SRGB(   sDiffuseMapSampler, tDiffuseMap );
SAMPLER_WRAP_LINEAR( sNormalMapSampler,  tNormalMap );

struct PSData_Refract {
    float4 P    : POSITION;
    float2 TC   : TEXCOORD0;
    float4 SC   : TEXCOORD1;
    float3 T2C0 : TEXCOORD2;
    float3 T2C1 : TEXCOORD3;
    float3 T2C2 : TEXCOORD4;
    #ifndef REFRACT_THICK
        float4 C : COLOR0;
    #endif
};

PSData_Refract Translucent_VS( MaterialVertex IN ) {
    PSData_Refract O;
    float3 P = SKIN_POINT( IN.Position, IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    O.SC = O.P;

    float3 T = SKIN_VECTOR( IN.Tangent,  IN );
    float3 B = SKIN_VECTOR( IN.Binormal, IN );
    float3 N = SKIN_VECTOR( IN.Normal,   IN );
    float3x3 o2c = (float3x3)mObjectToClip;
    O.T2C0 = mul( o2c, T );
    O.T2C1 = mul( o2c, B );
    O.T2C2 = mul( o2c, N );
    #ifndef REFRACT_THICK
        O.C = float4( DecodeSrgbApprox( IN.Color.rgb ), IN.Color.a );
    #endif
    return O;
}

float4 Translucent_PS( PSData_Refract IN ) : COLOR {
    float4 diff = tex2D( sDiffuseMapSampler, IN.TC );
    float3 tn   = ColorToUnitVector( tex2D( sNormalMapSampler, IN.TC ).xyz );
    float3 clipN = IN.T2C0 * tn.x + IN.T2C1 * tn.y + IN.T2C2 * tn.z;
    float2 baseUV = ClipToScreenUV( IN.SC );
    float invW = 1.0 / max( abs( IN.SC.w ), 1.0 );

    #ifdef REFRACT_BLUR
        float2 off = float2( clipN.x, -clipN.y ) * ( fInnerRefractScale * invW * 16.0 );
        float2 uv  = saturate( baseUV + off );
        float2 sp  = ( 1.0 / max( vScene_ScreenRes, 1.0 ) ) * max( fOuterRefractScale * 64.0, 1.0 );
        float3 bg  = ( tex2D( sCurFrameMapSampler, uv ).rgb
                     + tex2D( sCurFrameMapSampler, saturate( uv + float2(  sp.x,  sp.y ) ) ).rgb
                     + tex2D( sCurFrameMapSampler, saturate( uv + float2( -sp.x,  sp.y ) ) ).rgb
                     + tex2D( sCurFrameMapSampler, saturate( uv + float2(  sp.x, -sp.y ) ) ).rgb
                     + tex2D( sCurFrameMapSampler, saturate( uv + float2( -sp.x, -sp.y ) ) ).rgb ) * 0.2;
        bg = DecodeSrgbApprox( bg );
        return float4( bg * diff.rgb * IN.C.rgb, diff.a * IN.C.a );
    #elif defined( REFRACT_THICK )
        float2 off = float2( clipN.x, -clipN.y ) * ( fRefractScale * invW * 16.0 );
        float r = tex2D( sCurFrameMapSampler, saturate( baseUV + off * vChromaticSeparation.x ) ).r;
        float g = tex2D( sCurFrameMapSampler, saturate( baseUV + off * vChromaticSeparation.y ) ).g;
        float b = tex2D( sCurFrameMapSampler, saturate( baseUV + off * vChromaticSeparation.z ) ).b;
        float3 bg = DecodeSrgbApprox( float3( r, g, b ) );
        return float4( bg * diff.rgb, diff.a );
    #else
        float2 off = float2( clipN.x, -clipN.y ) * ( fRefractScale * invW * 16.0 );
        float3 bg  = DecodeSrgbApprox( tex2D( sCurFrameMapSampler, saturate( baseUV + off ) ).rgb );
        return float4( bg * diff.rgb * IN.C.rgb, diff.a * IN.C.a );
    #endif
}

technique Translucent {
    pass Draw {
        AlphaBlendEnable = True;
        SrcBlend         = SrcAlpha;
        #ifdef REFRACT_ADDITIVE
            DestBlend    = One;
        #else
            DestBlend    = InvSrcAlpha;
        #endif
        ZWriteEnable     = False;
        VertexShader     = compile vs_3_0 Translucent_VS();
        PixelShader      = compile ps_3_0 Translucent_PS();
        SRGBWriteEnable  = true;
    }
}

#endif // FEAR_SDK_REFRACT_COMMON_FXH
