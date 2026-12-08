#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lights.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float2 TexCoord : TEXCOORD0;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Sky dome material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true, "Sky texture" );
// Distinct sampler name lets the plugin recognize our sky shader without hardcoded bytecode hashes.
SAMPLER_WRAP( sSkyMapSampler, tDiffuseMap );

struct PSData_Sky {
    float4 P  : POSITION;
    float2 TC : TEXCOORD0;
};

PSData_Sky Sky_VS( MaterialVertex IN ) {
    PSData_Sky O;
    O.P  = TransformToClipSpace( SKIN_POINT( IN.Position, IN ) );
    O.TC = IN.TexCoord;
    return O;
}

float4 Sky_PS( PSData_Sky IN ) : COLOR {
    return tex2D( sSkyMapSampler, IN.TC ) * vObjectLightColor;
}

technique Translucent {
    pass Draw {
        AlphaRef        = 96;
        AlphaFunc       = Greater;
        AlphaTestEnable = True;
        SrcBlend        = One;
        DestBlend       = Zero;
        VertexShader    = compile vs_3_0 Sky_VS();
        PixelShader     = compile ps_3_0 Sky_PS();
    }
}
