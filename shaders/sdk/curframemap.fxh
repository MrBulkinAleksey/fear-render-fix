// Shared current-frame colour buffer sampler for refraction and glow shaders.

#ifndef FEAR_SDK_CURFRAMEMAP_FXH
#define FEAR_SDK_CURFRAMEMAP_FXH

#include "screencoords.fxh"

shared texture tCurFrameMap;
sampler2D sCurFrameMapSampler = sampler_state {
    Texture   = <tCurFrameMap>;
    MinFilter = Linear;
    MagFilter = Linear;
    MipFilter = None;
    AddressU  = Clamp;
    AddressV  = Clamp;
};

float2 ClipToScreenUV( float4 clipPos ) {
    float2 ndc = clipPos.xy / max( abs( clipPos.w ), 1e-4 );
    return float2( ndc.x * 0.5 + 0.5, -ndc.y * 0.5 + 0.5 );
}

#endif // FEAR_SDK_CURFRAMEMAP_FXH
