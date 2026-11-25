// Pieces of code the material patch (detail_texture.hpp) splices into Sikkmod's scene shaders, after their own reads
// of the diffuse and specular maps. Each is compiled alone (tools/embed_snippets.py): TEXCOORD0 (v0) is the material's
// texture coordinates and TEXCOORD1 (v1) the value the host shader just read; the result replaces that value.
sampler2D Diffuse : register(s0);
sampler2D Normal : register(s1);
float4 DiffuseSize : register(c0); // the diffuse map's width, height, 1 / width, 1 / height
float4 Antialias : register(c1);   // specular AA strength, the most it may take off the gloss

// FusionFix's bicubic filtering: where a texel of the diffuse map covers more than a pixel, a Catmull-Rom filter in
// five bilinear taps replaces the bilinear one, so the texture keeps its shapes instead of showing soft squares.
float4 Bicubic(float2 uv : TEXCOORD0, float4 base : TEXCOORD1) : COLOR0
{
    float2 texel = uv * DiffuseSize.xy;
    float2 footprint = max(abs(ddx(texel)), abs(ddy(texel)));
    float magnified = saturate((0.75 - max(footprint.x, footprint.y)) * 4);
    float2 centre = floor(texel - 0.5) + 0.5;
    float2 f = texel - centre;
    float2 w0 = f * (-0.5 + f * (1 - 0.5 * f));
    float2 w1 = 1 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 middle = (centre + w2 / w12) * DiffuseSize.zw;
    float2 before = (centre - 1) * DiffuseSize.zw;
    float2 after = (centre + 2) * DiffuseSize.zw;
    float4 cubic = tex2Dlod(Diffuse, float4(middle.x, before.y, 0, 0)) * (w12.x * w0.y)
        + tex2Dlod(Diffuse, float4(before.x, middle.y, 0, 0)) * (w0.x * w12.y)
        + tex2Dlod(Diffuse, float4(middle, 0, 0)) * (w12.x * w12.y)
        + tex2Dlod(Diffuse, float4(after.x, middle.y, 0, 0)) * (w3.x * w12.y)
        + tex2Dlod(Diffuse, float4(middle.x, after.y, 0, 0)) * (w12.x * w3.y);
    cubic /= w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return lerp(base, saturate(cubic), magnified);
}

// FusionFix's specular anti-aliasing: where the normal map turns within a pixel the highlight would sparkle, so the
// gloss in the specular map's alpha is lowered as much as the normals spread there (Toksvig-like).
float4 SpecularAntialias(float2 uv : TEXCOORD0, float4 specular : TEXCOORD1) : COLOR0
{
    float3 n = tex2D(Normal, uv).xyz * 2 - 1;
    float3 dx = ddx(n), dy = ddy(n);
    float spread = min((dot(dx, dx) + dot(dy, dy)) * Antialias.x, Antialias.y);
    return float4(specular.xyz, specular.w * (1 - spread));
}
