#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\transforms.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float2 TexCoord : TEXCOORD0;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Tinted skybox material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true, "Skybox texture" );
MIPARAM_VECTOR( vTintColor, 1.0f, 1.0f, 1.0f, "Skybox tint color" );
SAMPLER_WRAP_SRGB( sDiffuseMapSampler, tDiffuseMap );

struct VSOut {
    float4 P  : POSITION;
    float2 TC : TEXCOORD0;
};

VSOut Skybox_VS( MaterialVertex IN ) {
    VSOut O;
    O.P  = TransformToClipSpace( IN.Position );
    O.TC = IN.TexCoord;
    return O;
}

float4 Skybox_PS( VSOut IN ) : COLOR {
    float4 c = tex2D( sDiffuseMapSampler, IN.TC );
    return float4( c.rgb * vTintColor, c.a );
}

technique Translucent {
    pass Draw {
        VertexShader    = compile vs_3_0 Skybox_VS();
        PixelShader     = compile ps_3_0 Skybox_PS();
        SRGBWriteEnable = true;
    }
}
