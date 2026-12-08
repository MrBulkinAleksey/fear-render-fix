#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lights.fxh"
#include "..\..\sdk\curframemap.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float3 Normal   : NORMAL;
    float3 Tangent  : TANGENT;
    float3 Binormal : BINORMAL;
    float2 TexCoord : TEXCOORD0;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Neon/fluorescent outer glow material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_FLOAT( fBlurScale,              3.0,   "Blur amount" );
MIPARAM_FLOAT( fNearBlur,               100.0, "Near blur distance" );
MIPARAM_FLOAT( fFarBlur,                300.0, "Far blur distance" );
MIPARAM_FLOAT( fFakeLighting,           0.125, "Viewer-oriented shading" );
MIPARAM_FLOAT( fBlurContribution,       0.5,   "Blurred interior weight" );
MIPARAM_FLOAT( fEmissiveContribution,   0.6,   "Emissive map weight" );
MIPARAM_FLOAT( fGlowOverridePrevention, 0.25,  "Grazing glow attenuation" );
MIPARAM_TEXTURE( tEmissiveMap, 0, 0, "", true,  "Emissive map" );
MIPARAM_TEXTURE( tGlowMap,     0, 1, "", false, "Glow map" );

SAMPLER_WRAP_SRGB( sEmissiveMapSampler, tEmissiveMap );
SAMPLER_WRAP_SRGB( sGlowMapSampler,     tGlowMap );

float4 Ambient_VS( MaterialVertex IN ) : POSITION {
    return TransformToClipSpace( SKIN_POINT( IN.Position, IN ) );
}

float4 Ambient_PS() : COLOR {
    return float4( 0.0, 0.0, 0.0, 0.0 );
}

technique Ambient {
    pass Draw {
        ColorWriteEnable = 0;
        ZWriteEnable     = True;
        VertexShader     = compile vs_3_0 Ambient_VS();
        PixelShader      = compile ps_3_0 Ambient_PS();
    }
}

struct PSData_Neon {
    float4 P  : POSITION;
    float2 TC : TEXCOORD0;
    float3 V  : TEXCOORD1;
    float3 N  : TEXCOORD2;
    float4 SC : TEXCOORD3;
};

PSData_Neon Translucent_VS( MaterialVertex IN ) {
    PSData_Neon O;
    float3 P = SKIN_POINT( IN.Position, IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    O.V  = vObjectSpaceEyePos - P;
    O.N  = SKIN_VECTOR( IN.Normal, IN );
    O.SC = O.P;
    return O;
}

float4 Translucent_PS( PSData_Neon IN ) : COLOR {
    float2 uv = ClipToScreenUV( IN.SC );
    float dist = length( IN.V );
    float blurAmt = lerp( fBlurScale, 0.5, saturate( ( dist - fNearBlur ) / max( fFarBlur - fNearBlur, 1.0 ) ) );
    float2 px = ( 1.0 / max( vScene_ScreenRes, 1.0 ) ) * blurAmt;

    float3 bg = ( tex2D( sCurFrameMapSampler, uv ).rgb
                + tex2D( sCurFrameMapSampler, uv + float2(  px.x,  px.y ) ).rgb
                + tex2D( sCurFrameMapSampler, uv + float2( -px.x,  px.y ) ).rgb
                + tex2D( sCurFrameMapSampler, uv + float2(  px.x, -px.y ) ).rgb
                + tex2D( sCurFrameMapSampler, uv + float2( -px.x, -px.y ) ).rgb ) * 0.2;
    bg = DecodeSrgbApprox( bg );

    float3 em   = tex2D( sEmissiveMapSampler, IN.TC ).rgb;
    float3 glow = tex2D( sGlowMapSampler, IN.TC ).rgb;
    float ndotv = saturate( abs( dot( normalize( IN.V ), normalize( IN.N ) ) ) );

    float3 base = bg * fBlurContribution + em * fEmissiveContribution + ndotv * fFakeLighting;
    float3 col  = base + glow * ( 1.0 - ndotv * fGlowOverridePrevention );
    return float4( col, 1.0 );
}

technique Translucent {
    pass Draw {
        ZWriteEnable    = False;
        VertexShader    = compile vs_3_0 Translucent_VS();
        PixelShader     = compile ps_3_0 Translucent_PS();
        SRGBWriteEnable = true;
    }
}
