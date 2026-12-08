#ifndef FEAR_SDK_SKELETAL_FXH
#define FEAR_SDK_SKELETAL_FXH

#ifdef SKELETAL_MATERIAL
    shared float3x4 mModelObjectNodes[24];

    float3 SkinPoint( float3 p, float4 w, int4 idx ) {
        return mul( mModelObjectNodes[idx.x], float4( p, 1.0 ) ) * w.x +
               mul( mModelObjectNodes[idx.y], float4( p, 1.0 ) ) * w.y +
               mul( mModelObjectNodes[idx.z], float4( p, 1.0 ) ) * w.z;
    }

    float3 SkinVector( float3 v, float4 w, int4 idx ) {
        return mul( (float3x3)mModelObjectNodes[idx.x], v ) * w.x +
               mul( (float3x3)mModelObjectNodes[idx.y], v ) * w.y +
               mul( (float3x3)mModelObjectNodes[idx.z], v ) * w.z;
    }

    #define DECLARE_SKELETAL_WEIGHTS \
        float4 BlendWeight : BLENDWEIGHT; \
        float4 BlendIndex  : BLENDINDICES;

    #define SKIN_POINT( Point, Vert )   SkinPoint( Point, Vert.BlendWeight, D3DCOLORtoUBYTE4( Vert.BlendIndex ) )
    #define SKIN_VECTOR( Vector, Vert ) SkinVector( Vector, Vert.BlendWeight, D3DCOLORtoUBYTE4( Vert.BlendIndex ) )
    #define GBUFFER_SURFACE_MARK 0.75
#else
    #define DECLARE_SKELETAL_WEIGHTS
    #define SKIN_POINT( Point, Vert )   ( Point )
    #define SKIN_VECTOR( Vector, Vert ) ( Vector )
    #define GBUFFER_SURFACE_MARK 1.0
#endif

#endif
