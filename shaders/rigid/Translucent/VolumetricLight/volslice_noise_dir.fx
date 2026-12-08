#include "..\..\..\sdk\basedefs.fxh"
#include "..\..\..\sdk\transforms.fxh"
#include "..\..\..\sdk\depthencode.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float4 LightPos : TEXCOORD0;
    float4 Color    : COLOR0;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Volumetric lighting slice shader." );

MIPARAM_TEXTURE( tCookieMap, 0, 1, "", false, "Cookie texture" );
MIPARAM_TEXTURE( tAttenuationMap, 0, 2, "", false, "Attenuation texture" );
MIPARAM_FLOAT( fNoiseScale, 1.0, "Noise scale" );
MIPARAM_FLOAT( fNoiseIntensity, 0.5, "Noise intensity" );
MIPARAM_FLOAT( fDistanceAttenuationScale, 1.0, "Distance attenuation scale" );

SAMPLER_CLAMP( sCookieMapSampler, tCookieMap );
SAMPLER_CLAMP( sAttenuationMapSampler, tAttenuationMap );

#define VOL_DIR
#define VOL_NOISE
#include "..\..\..\sdk\volslice_common.fxh"
