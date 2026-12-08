#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lighting.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float3 Normal   : NORMAL;
    float2 TexCoord : TEXCOORD0;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Flat PBR translucent glass material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_FLOAT( fMaxSpecularPower, 64, "Maximum specular power" );
MIPARAM_TEXTURE( tDiffuseMap,  0, 0, "", true,  "Diffuse map" );
MIPARAM_TEXTURE( tSpecularMap, 0, 1, "", false, "Specular map" );

SAMPLER_WRAP_SRGB( sDiffuseMapSampler,  tDiffuseMap );
SAMPLER_WRAP(      sSpecularMapSampler, tSpecularMap );

#define GLASS_FLAT
#include "..\..\sdk\glass_material.fxh"
