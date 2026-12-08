#include "..\sdk\basedefs.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Copies the stencil shadow mask into the depth-stencil target alpha channel." );

struct VSOut {
    float4 Position : POSITION;
};

VSOut CopyStencil_VS( MaterialVertex IN ) {
    VSOut O;
    O.Position = float4( IN.Position, 1.0 );
    return O;
}

float4 CopyStencil_PS() : COLOR {
    return float4( 1.0, 1.0, 1.0, 1.0 );
}

technique Translucent {
    pass Draw {
        VertexShader = compile vs_3_0 CopyStencil_VS();
        PixelShader  = compile ps_3_0 CopyStencil_PS();
    }
}
