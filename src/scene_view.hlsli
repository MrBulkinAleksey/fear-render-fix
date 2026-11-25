// Reconstruction shared by the pre-HUD screen-space lighting passes.
float ViewZ(float2 uv)
{
    float z = dot(tex2Dlod(Depth, float4(uv, 0, 0)).rgb, float3(1, 1.0 / 256, 1.0 / 65536)) * Frame.z;
    return z > 0 ? (z - Frame.w) / Settings.x : 0;
}

float3 ViewPosition(float2 uv, float z)
{
    float2 ndc = (uv - 0.5 * Frame.xy) * float2(2, -2) + float2(-1, 1);
    return float3((ndc - Project.zw) * Project.xy * z, z);
}

float2 ViewUV(float3 p)
{
    float2 ndc = p.xy / (p.z * Project.xy) + Project.zw;
    return ndc * float2(0.5, -0.5) + 0.5 + 0.5 * Frame.xy;
}

float3 ReceiverNormal(float2 uv, float3 p)
{
    float2 x = float2(Frame.x, 0);
    float2 y = float2(0, Frame.y);
    float l = ViewZ(uv - x), r = ViewZ(uv + x);
    float u = ViewZ(uv - y), d = ViewZ(uv + y);
    bool left = abs(l - p.z) < abs(r - p.z);
    bool up = abs(u - p.z) < abs(d - p.z);
    float zx = left ? l : r, zy = up ? u : d;
    if (min(zx, zy) <= 0) return 0;
    float3 dx = ViewPosition(left ? uv - x : uv + x, zx) - p;
    float3 dy = ViewPosition(up ? uv - y : uv + y, zy) - p;
    float3 n = cross(dx, dy);
    n *= rsqrt(max(dot(n, n), 1.0e-6));
    return dot(n, p) > 0 ? -n : n;
}

// The material's normal from the G-buffer in view space, facing the camera, or the one reconstructed from depth
float3 SurfaceNormal(float2 uv, float3 p)
{
    if (GBuffer.x > 0) {
        float4 stored = tex2Dlod(GBufferNormal, float4(uv, 0, 0));
        if (stored.a > 0.5) {
            float3 world = stored.xyz * 2 - 1;
            float3 n = float3(dot(WorldToView[0].xyz, world), dot(WorldToView[1].xyz, world), dot(WorldToView[2].xyz, world));
            n *= rsqrt(max(dot(n, n), 1e-6));
            return dot(n, p) > 0 ? -n : n;
        }
    }
    return ReceiverNormal(uv, p);
}
