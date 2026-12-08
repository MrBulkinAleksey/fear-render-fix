#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lighting.fxh"
#include "..\..\sdk\depthencode.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float3 Normal   : NORMAL;
    float3 Tangent  : TANGENT;
    float3 Binormal : BINORMAL;
    float2 TexCoord : TEXCOORD0;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "PBR terrain material with detail normal map." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap,      0, 0, "", true,  "Diffuse map" );
MIPARAM_TEXTURE( tEmissiveMap,     0, 1, "", false, "Emissive map" );
MIPARAM_TEXTURE( tNormalMap,       0, 2, "", false, "Normal map" );
MIPARAM_TEXTURE( tDetailNormalMap, 0, 3, "", false, "Detail normal map" );
MIPARAM_FLOAT( fDetailScale, 32.0, "Detail normal scale" );
MIPARAM_FLOAT( fDetailDepth, 0.5,  "Detail normal depth" );

SAMPLER_WRAP_SRGB(   sDiffuseMapSampler,      tDiffuseMap );
SAMPLER_WRAP_SRGB(   sEmissiveMapSampler,     tEmissiveMap );
SAMPLER_WRAP_LINEAR( sNormalMapSampler,       tNormalMap );
SAMPLER_WRAP_LINEAR( sDetailNormalMapSampler, tDetailNormalMap );

#define MAT_NO_SPECULAR
#include "..\..\sdk\standard_material.fxh"
