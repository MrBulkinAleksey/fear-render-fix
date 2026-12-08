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
DECLARE_DESCRIPTION( "PBR cloth material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_FLOAT( fRimScale, 2.0, "Rim lighting scale" );
MIPARAM_TEXTURE( tDiffuseMap,  0, 0, "", true,  "Diffuse map" );
MIPARAM_TEXTURE( tEmissiveMap, 0, 1, "", false, "Emissive map" );
MIPARAM_TEXTURE( tRimMap,      0, 2, "", false, "Rim map" );
MIPARAM_TEXTURE( tNormalMap,   0, 3, "", false, "Normal map" );

SAMPLER_WRAP_SRGB(   sDiffuseMapSampler,  tDiffuseMap );
SAMPLER_WRAP_SRGB(   sEmissiveMapSampler, tEmissiveMap );
SAMPLER_WRAP_SRGB(   sRimMapSampler,      tRimMap );
SAMPLER_WRAP_LINEAR( sNormalMapSampler,   tNormalMap );

#define MAT_NO_SPECULAR
#include "..\..\sdk\standard_material.fxh"
