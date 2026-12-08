#ifndef FEAR_SDK_DEPTHENCODE_FXH
#define FEAR_SDK_DEPTHENCODE_FXH

#include "basedefs.fxh"

// RGB = 24-bit packed clip-space Z / (fScene_FarZ * 4), A = stencil mask.
shared texture tDepthMap;
SAMPLER_CLAMP_POINT_NOMIP_BORDER( sDepthMapSampler, tDepthMap, { 0, 0, 0, 0 } );

// Engine lookup textures for 24-bit RGB depth packing (matches vanilla fogvolume shaders).
shared texture tDepth_EncodeMapRG;
SAMPLER_WRAP_POINT( sDepth_EncodeMapRGSampler, tDepth_EncodeMapRG );

shared texture tDepth_EncodeMapBA;
SAMPLER_WRAP_POINT( sDepth_EncodeMapBASampler, tDepth_EncodeMapBA );

shared float fScene_FarZ;

#define FARZ_OVERLAP 4.0

float AdjustZ( float z ) {
    return z / ( fScene_FarZ * FARZ_OVERLAP );
}

float UnAdjustZ( float z ) {
    return z * ( fScene_FarZ * FARZ_OVERLAP );
}

float DecodeDepth_Raw( float3 rgb ) {
    return dot( rgb, float3( 1.0, 1.0 / 256.0, 1.0 / 65536.0 ) );
}

float DecodeDepth_Raw( float4 rgba ) {
    return DecodeDepth_Raw( rgba.rgb );
}

float DecodeDepth( float3 rgb ) {
    return UnAdjustZ( DecodeDepth_Raw( rgb ) );
}

float DecodeDepth( float4 rgba ) {
    return UnAdjustZ( DecodeDepth_Raw( rgba.rgb ) );
}

void GetDepthEncodeCoords( float clipZ, out float2 rg, out float2 ba ) {
    float z = AdjustZ( clipZ );
    rg = float2( z, z * 256.0 );
    ba = float2( z * 65536.0, 0.5 );
}

float4 EncodeDepth_PS( float2 rg : TEXCOORD0, float2 ba : TEXCOORD1 ) : COLOR {
    return tex2Dlod( sDepth_EncodeMapRGSampler, float4( rg, 0.0, 0.0 ) ) +
           tex2Dlod( sDepth_EncodeMapBASampler, float4( ba, 0.0, 0.0 ) );
}

#define ENCODE_DEPTH_DEFAULT( VertexStruct ) \
struct PSData_Depth { \
    float4 Position : POSITION; \
    float2 DepthRG  : TEXCOORD0; \
    float2 DepthBA  : TEXCOORD1; \
}; \
PSData_Depth Encode_Depth_VS( VertexStruct IN ) { \
    PSData_Depth OUT; \
    OUT.Position = TransformToClipSpace( GetPosition( IN ) ); \
    GetDepthEncodeCoords( OUT.Position.z, OUT.DepthRG, OUT.DepthBA ); \
    return OUT; \
} \
technique FogVolume_Depth { \
    pass Draw { \
        VertexShader = compile vs_3_0 Encode_Depth_VS(); \
        PixelShader  = compile ps_3_0 EncodeDepth_PS(); \
    } \
}

#define ENCODE_DEPTH_ALPHATEST( VertexStruct ) \
struct PSData_DepthAlpha { \
    float4 Position : POSITION; \
    float2 DepthRG  : TEXCOORD0; \
    float2 DepthBA  : TEXCOORD1; \
    float2 TexCoord : TEXCOORD2; \
}; \
PSData_DepthAlpha Encode_DepthAlpha_VS( VertexStruct IN ) { \
    PSData_DepthAlpha OUT; \
    OUT.Position = TransformToClipSpace( GetPosition( IN ) ); \
    GetDepthEncodeCoords( OUT.Position.z, OUT.DepthRG, OUT.DepthBA ); \
    OUT.TexCoord = IN.TexCoord; \
    return OUT; \
} \
float4 Encode_DepthAlpha_PS( PSData_DepthAlpha IN ) : COLOR { \
    float alpha = tex2D( sDiffuseMapSampler, IN.TexCoord ).a; \
    float4 depth = tex2Dlod( sDepth_EncodeMapRGSampler, float4( IN.DepthRG, 0.0, 0.0 ) ) + \
                   tex2Dlod( sDepth_EncodeMapBASampler, float4( IN.DepthBA, 0.0, 0.0 ) ); \
    return float4( depth.rgb, alpha ); \
} \
technique FogVolume_Depth { \
    pass Draw { \
        AlphaTestEnable = True; \
        AlphaFunc       = GreaterEqual; \
        AlphaRef        = 128; \
        VertexShader    = compile vs_3_0 Encode_DepthAlpha_VS(); \
        PixelShader     = compile ps_3_0 Encode_DepthAlpha_PS(); \
    } \
}

#endif
