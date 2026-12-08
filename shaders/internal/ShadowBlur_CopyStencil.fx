#include "..\sdk\basedefs.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Copies the stencil shadow mask into the depth-stencil target alpha channel." );

float4 PassThrough_VS( float3 pos : POSITION ) : POSITION {
    return float4( pos, 1.0 );
}

float4 White_PS() : COLOR {
    return float4( 1.0, 1.0, 1.0, 1.0 );
}

float4 Black_PS() : COLOR {
    return float4( 0.0, 0.0, 0.0, 0.0 );
}

vertexshader vsPassthrough = compile vs_3_0 PassThrough_VS();

technique Translucent {
    pass White {
        VertexShader = <vsPassthrough>;
        PixelShader  = compile ps_3_0 White_PS();
    }
    pass Black {
        StencilFunc  = NotEqual;
        VertexShader = <vsPassthrough>;
        PixelShader  = compile ps_3_0 Black_PS();
    }
}
