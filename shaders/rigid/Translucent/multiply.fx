#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\transforms.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float2 TexCoord : TEXCOORD0;
    float4 Color    : COLOR0;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Multiplicative translucent decal/effect material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true, "Diffuse map" );
SAMPLER_WRAP( sDiffuseMapSampler, tDiffuseMap );

struct VSOut {
    float4 P     : POSITION;
    float2 TC    : TEXCOORD0;
    float4 Color : COLOR0;
};

VSOut Multiply_VS( MaterialVertex IN ) {
    VSOut O;
    O.P     = TransformToClipSpace( IN.Position );
    O.TC    = IN.TexCoord;
    O.Color = IN.Color;
    return O;
}

float4 Multiply_PS( VSOut IN ) : COLOR {
    float4 tex = tex2D( sDiffuseMapSampler, IN.TC );
    return lerp( float4( 1.0, 1.0, 1.0, 1.0 ), tex * IN.Color, tex.a * IN.Color.a );
}

technique Translucent {
    pass p0 {
        CullMode     = None;
        SrcBlend     = Zero;
        DestBlend    = SrcColor;
        FogColor     = 0xFFFFFFFF;
        VertexShader = compile vs_3_0 Multiply_VS();
        PixelShader  = compile ps_3_0 Multiply_PS();
    }
}
