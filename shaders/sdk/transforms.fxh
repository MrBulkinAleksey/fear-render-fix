#ifndef FEAR_SDK_TRANSFORMS_FXH
#define FEAR_SDK_TRANSFORMS_FXH

shared float4x4 mObjectToClip;
shared float4x4 mObjectToWorld;
shared float3   vObjectSpaceEyePos;

float4 TransformToClipSpace( float3 p ) { return mul( mObjectToClip, float4( p, 1.0 ) ); }
float4 TransformToClipSpace( float4 p ) { return mul( mObjectToClip, p ); }
float4 TransformNToClipSpace( float3 v ) { return mul( mObjectToClip, float4( v, 0.0 ) ); }

#endif
