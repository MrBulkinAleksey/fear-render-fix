// Screen-space subsurface scattering for skin (separable, after Jimenez et al. 2015), in two full-resolution passes
// along X and then Y. Light that enters skin comes out a little further on, red the furthest: each channel of the lit
// scene is blurred with its own Gaussian, red the widest, across the surface's own pixels only. The kernel is sized in
// game units at the pixel's depth, so a face far away blurs as little as it should.
//
// Skin: a skinned model's ambient draw marks the G-buffer's albedo alpha (gbuffer.hpp), and its diffuse colour is
// flesh-toned. Clothes, armour, gloves and the weapon in hand are skinned too, but not flesh-toned.
sampler2D Scene : register(s0);          // the scene (first pass) or the first pass's result
sampler2D Depth : register(s1);          // Sikkmod's packed depth
sampler2D GBufferAlbedo : register(s7);  // the diffuse map's colour; alpha 1 world, 0.75 skinned model, 0 not drawn
float4 Frame : register(c0);             // inverse render size, packed Z scale, Z intercept
float4 Project : register(c1);           // reciprocal projection scale X/Y, projection center X/Y
float4 Settings : register(c2);          // clip Z slope, unused here
float4 GBuffer : register(c13);          // x 1 when the G-buffer holds this frame, y 1 when its albedo reads back linear
float4 Scatter : register(c14);          // direction x, y (1,0 or 0,1), width in game units (red's 3 sigma), strength

float ViewZ(float2 uv)
{
    float z = dot(tex2Dlod(Depth, float4(uv, 0, 0)).rgb, float3(1, 1.0 / 256, 1.0 / 65536)) * Frame.z;
    return z > 0 ? (z - Frame.w) / Settings.x : 0;
}

// 0..1: a skinned model's surface with a flesh-toned diffuse colour
float SkinMask(float2 uv)
{
    float4 material = tex2Dlod(GBufferAlbedo, float4(uv, 0, 0));
    if (material.a < 0.6 || material.a > 0.9) return 0;
    // The test in gamma space, where the hues are judged by eye
    float3 c = GBuffer.y > 0 ? sqrt(material.rgb) : material.rgb;
    float r = max(c.r, 1e-3);
    float warmth = (c.r - c.b) / r;    // skin 0.2-0.6; grey cloth 0, khaki and leather higher
    float green = c.g / r;             // skin 0.55-0.9; red cloth lower
    float order = step(c.b, c.g) * step(c.g, c.r);
    return order * smoothstep(0.08, 0.18, c.r) * smoothstep(0.98, 0.9, c.r) *
        smoothstep(0.08, 0.18, warmth) * smoothstep(0.75, 0.62, warmth) *
        smoothstep(0.42, 0.52, green) * smoothstep(0.95, 0.88, green);
}

float4 SkinScatter(float2 uv : TEXCOORD0) : COLOR0
{
    float4 center = tex2Dlod(Scene, float4(uv, 0, 0));
    if (GBuffer.x <= 0) return center;
    float skin = SkinMask(uv);
    float z = ViewZ(uv);
    if (skin <= 0 || z <= 0) return Scatter.w < 0 ? float4(center.rgb * 0.35, center.a) : center;
    // Mask view: skin in red
    if (Scatter.w < 0) return float4(lerp(center.rgb * 0.35, float3(1, 0.1, 0.1), skin), center.a);

    // Pixels per game unit at this depth along the pass's direction
    float2 pixelsPerUnit = 0.5 / (Project.xy * z * Frame.xy);
    float2 unitUV = Scatter.xy * pixelsPerUnit * Frame.xy;
    float width = Scatter.z;
    // Under half a pixel per tap the blur would do nothing
    if (dot(Scatter.xy, pixelsPerUnit) * width < 1) return center;

    // Each channel's sigma: red the widest (skin's diffusion profile: red some 3x green, 5x blue)
    float3 sigma = width / 3 * float3(1, 0.4, 0.22);
    float3 inverse = -0.5 / (sigma * sigma);
    float3 lit = center.rgb * center.rgb;
    float3 sum = lit;
    float3 total = 1;
    [loop]
    for (int i = 1; i <= 12; ++i) {
        // Six taps out to the width on each side, the sides taken in turn
        float k = floor((i + 1) * 0.5);
        float t = width * k / 6;
        float3 weight = exp(t * t * inverse);
        {
            float2 at = uv + (2 * k == i ? t : -t) * unitUV;
            float3 tap = tex2Dlod(Scene, float4(at, 0, 0)).rgb;
            // Follow the surface: a tap off the skin or across a depth step gives the centre's own light
            float follow = SkinMask(at) * saturate(1 - abs(ViewZ(at) - z) / (0.5 * width + 0.01 * z));
            sum += weight * lerp(lit, tap * tap, follow);
            total += weight;
        }
    }
    float3 scattered = sqrt(sum / total);
    return float4(lerp(center.rgb, scattered, skin * Scatter.w), center.a);
}
