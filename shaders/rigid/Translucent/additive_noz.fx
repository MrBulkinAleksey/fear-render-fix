#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lights.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float2 TexCoord : TEXCOORD0;
    float4 Color    : COLOR0;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Additive translucent material without depth test." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true, "Diffuse map" );
SAMPLER_WRAP_SRGB( sDiffuseMapSampler, tDiffuseMap );

struct VSOut {
    float4 P     : POSITION;
    float2 TC    : TEXCOORD0;
    float4 Color : COLOR0;
};

VSOut AdditiveNoZ_VS( MaterialVertex IN ) {
    VSOut O;
    O.P     = TransformToClipSpace( IN.Position );
    O.TC    = IN.TexCoord;
    O.Color = IN.Color;
    return O;
}

float4 AdditiveNoZ_PS( VSOut IN ) : COLOR {
    float4 tex = tex2D( sDiffuseMapSampler, IN.TC );
    return float4( tex.rgb * DecodeSrgbApprox( IN.Color.rgb ), tex.a * IN.Color.a );
}

technique Translucent {
    pass p0 {
        CullMode        = None;
        ZEnable         = False;
        SrcBlend        = SrcAlpha;
        DestBlend       = One;
        VertexShader    = compile vs_3_0 AdditiveNoZ_VS();
        PixelShader     = compile ps_3_0 AdditiveNoZ_PS();
        SRGBWriteEnable = true;
    }
}
