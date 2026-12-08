#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lights.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float2 TexCoord : TEXCOORD0;
    #ifndef SKELETAL_MATERIAL
        float4 Color : COLOR0;
    #endif
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Additive translucent material for lamp glows, coronas, and sparks." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true, "Diffuse map" );
SAMPLER_WRAP_SRGB( sDiffuseMapSampler, tDiffuseMap );

struct VSOut {
    float4 P     : POSITION;
    float2 TC    : TEXCOORD0;
    float4 Color : TEXCOORD1;
};

VSOut Additive_VS( MaterialVertex IN ) {
    VSOut O;
    O.P     = TransformToClipSpace( SKIN_POINT( IN.Position, IN ) );
    O.TC    = IN.TexCoord;
    float4 c = float4( DecodeSrgbApprox( vObjectLightColor.rgb ), vObjectLightColor.a );
    #ifndef SKELETAL_MATERIAL
        c *= float4( DecodeSrgbApprox( IN.Color.rgb ), IN.Color.a );
    #endif
    O.Color = c;
    return O;
}

float4 Additive_PS( VSOut IN ) : COLOR {
    float4 tex = tex2D( sDiffuseMapSampler, IN.TC );
    return float4( tex.rgb * IN.Color.rgb, tex.a * IN.Color.a );
}

technique Translucent {
    pass p0 {
        CullMode        = CCW;
        SrcBlend        = SrcAlpha;
        DestBlend       = One;
        FogEnable       = False;
        ZWriteEnable    = False;
        VertexShader    = compile vs_3_0 Additive_VS();
        PixelShader     = compile ps_3_0 Additive_PS();
        SRGBWriteEnable = true;
    }
}
