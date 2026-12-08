#ifndef FEAR_SDK_CLIPMAP_FXH
#define FEAR_SDK_CLIPMAP_FXH

shared texture tClipMap;
sampler sClipMapSampler = sampler_state {
    texture = <tClipMap>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = Point;
    MagFilter = Point;
};

float2 GetClipInterpolants( float4 plane0, float3 v0, float4 plane1, float3 v1 ) {
    return float2( -dot( plane0, float4( v0, 1.0 ) ) + 0.5, -dot( plane1, float4( v1, 1.0 ) ) + 0.5 );
}

float2 GetSpotProjectorClipInterpolants( float3 pos ) {
    return GetClipInterpolants( vSpotProjector_ClipNear, pos, float4( 0.0, 0.0, 0.0, 1.0 ), float3( 0.0, 0.0, 0.0 ) );
}

float GetClipResult( float2 uv ) {
    return tex2Dlod( sClipMapSampler, float4( uv, 0.0, 0.0 ) ).w;
}

#endif
