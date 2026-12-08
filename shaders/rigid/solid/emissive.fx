#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lighting.fxh"
#include "..\..\sdk\depthencode.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float3 Normal   : NORMAL;
    float2 TexCoord : TEXCOORD0;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Self-illuminated emissive material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tEmissiveMap, 0, 0, "", true, "Emissive map" );
SAMPLER_WRAP_SRGB( sEmissiveMapSampler, tEmissiveMap );

float3 GetPosition( MaterialVertex v ) {
    return SKIN_POINT( v.Position, v );
}

struct PSData_Emissive {
    float4 P  : POSITION;
    float2 TC : TEXCOORD0;
    float3 N  : TEXCOORD1;
};

PSData_Emissive Ambient_VS( MaterialVertex IN ) {
    PSData_Emissive O;
    O.P  = TransformToClipSpace( GetPosition( IN ) );
    O.TC = IN.TexCoord;
    O.N  = mul( (float3x3)mObjectToWorld, SKIN_VECTOR( IN.Normal, IN ) );
    return O;
}

AmbientMRT Ambient_PS( PSData_Emissive IN ) {
    float3 emissive = tex2D( sEmissiveMapSampler, IN.TC ).rgb;
    AmbientMRT o;
    o.Color    = float4( emissive * 1.15, 1.0 );
    o.Normal   = float4( UnitVectorToColor( normalize( IN.N ) ), 1.0 );
    o.Albedo   = float4( emissive, GBUFFER_SURFACE_MARK );
    o.Specular = float4( 0.12, 0.12, 0.12, 0.10 );
    return o;
}

technique Ambient {
    pass Draw {
        VertexShader    = compile vs_3_0 Ambient_VS();
        PixelShader     = compile ps_3_0 Ambient_PS();
        SRGBWriteEnable = true;
    }
}

ENCODE_DEPTH_DEFAULT( MaterialVertex )
