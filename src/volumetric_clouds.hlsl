// F.E.A.R. port of FusionFix's Clouds.fx. Linked after the native sky shader so that
// the engine's sky geometry, alpha test, and depth test define exactly where it is visible.
float4 RayX : register(c210); // .w = 1 when D3DRS_SRGBWRITEENABLE is active (linear output), 0 for sRGB output
float4 RayY : register(c211); // .w = 1 for straight-alpha overlay over an already-drawn starry sky dome
float4 RayZ : register(c212); // .w = frame index & 63 for temporal IGN raymarch jitter
float4 CloudSettings : register(c213); // wind in metres, nominal coverage, opacity, evolution
sampler2D CoverageTex : register(s14);
sampler3D DetailTex : register(s15);

static const float Base = 600.0;
static const float Thickness = 1200.0;
static const float CoverageScale = 16000.0;
static const float DetailScale = 1300.0;
static const float Sigma = 0.03 * 1.33;
static const float Translucency = 0.25 * 1.2;
static const float LightAbsorption = 0.35 * 0.9;
static const float Detail = 0.6 * 1.1;
static const float3 LightDir = float3(-0.50, 0.48, 0.72);
static const float2 WindDir = float2(0.9293, 0.3697);

float EdgeWeight(float d)
{
    float x = saturate(1.0 - d);
    return x * (2.0 - x);
}

// The FusionFix fair-weather shape, with its weather map, rounded base, Worley erosion and
// nonlinear density compressor. The light's march uses the same field without erosion.
float Density(float3 p, float cover, float2 weatherShape, bool detail, out float crease, out float soft)
{
    crease = 0.0;
    soft = 0.0;
    const float2 wind = WindDir * CloudSettings.x;
    const float h = (p.z - weatherShape.x) / weatherShape.y;
    if (h <= 0.0 || h >= 1.0)
        return 0.0;

    float2 uv = (p.xy + wind + WindDir * (120.0 * h)) / CoverageScale;
    const float3 noiseOffset = float3(wind / (2.0 * DetailScale), CloudSettings.w);
    float2 wander = 0.0;
    if (detail)
    {
        wander = tex3Dlod(DetailTex, float4(p * (0.35 / DetailScale) + noiseOffset, 0.0)).rg - 0.5;
        uv += wander * (150.0 / CoverageScale);
    }
    const float2 texel = uv * 1024.0 - 0.5;
    const float2 cell = floor(texel);
    float2 f = texel - cell;
    f = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    const float c = tex2Dlod(CoverageTex, float4((cell + f + 0.5) / 1024.0, 0.0, 0.0)).r;
    float d = saturate((c - (1.0 - cover)) / max(cover, 0.01));
    d *= d;
    const float curl = max(1.0 - 4.0 * h, 0.0);
    const float dome = h * sqrt(h) * 1.15 + 0.15 * curl * curl;
    d = saturate((d - dome) / max(1.0 - dome, 0.05)) * smoothstep(1.0, 0.85, h);
    if (d <= 0.0)
        return 0.0;

    if (detail)
    {
        const float3 q = p / DetailScale + noiseOffset + wander.xyx * (1.2 * h);
        const float2 billow = tex3Dlod(DetailTex, float4(q, 0.0)).rg;
        const float n = 1.0 - billow.r;
        crease = n;
        d -= Detail * 1.5 * n * n;
        const float m = 1.0 - tex3Dlod(DetailTex, float4(q * 5.5 + 0.37 + (billow.rgr - 0.5), 0.0)).r;
        d -= Detail * 0.8 * m * (0.6 * m + 0.4) * sqrt(EdgeWeight(d));
        d -= Detail * 0.7 * n * saturate(1.0 - h * 8.0);
        if (d <= 0.0)
            return 0.0;
    }

    soft = d;
    const float k = lerp(3.0, 12.0, h);
    return d * (1.0 + k) / (1.0 + k * d) * lerp(0.5, 1.0, smoothstep(0.02, 0.2, h));
}

float4 VolumetricClouds(float4 sky : COLOR0, float2 pixel : VPOS) : COLOR0
{
    const bool overlay = RayY.w > 0.5;
    const float3 screen = float3(pixel, 1.0);
    // F.E.A.R. is Y-up. The FusionFix cloud field is Z-up.
    const float3 ray = normalize(float3(dot(screen, RayX.xyz), dot(screen, RayZ.xyz), dot(screen, RayY.xyz)));
    if (ray.z <= 0.04)
        return overlay ? float4(0, 0, 0, 0) : sky;

    const float first = Base / ray.z;
    const float last = min((Base + Thickness * 1.25) / ray.z, 16000.0);
    const float stepLength = (last - first) / 48.0;
    if (stepLength <= 0.0)
        return overlay ? float4(0, 0, 0, 0) : sky;

    const float cosTheta = dot(ray, LightDir);
    const float powderView = 0.35 - 0.35 * cosTheta;
    float transmittance = 1.0;
    float sunSum = 0.0, shadeSum = 0.0, silver = 0.0, glow = 0.0;
    float firstHit = last;
    // Temporal interleaved gradient noise breaks up raymarch contour banding ("stepping") at grazing angles;
    // FSR TAA resolves the fine jitter into smooth clouds. Keep the light march unjittered to avoid dot grids.
    const float2 jitterPixel = pixel + 5.588238 * RayZ.w;
    const float startJitter = frac(52.9829189 * frac(dot(jitterPixel, float2(0.06711056, 0.00583715))));
    float distance = first + startJitter * stepLength;
    // A single native sky draw uses a shorter budget than the half-resolution FusionFix scene pass.
    [loop]
    for (int i = 0; i < 48; ++i)
    {
        const float3 p = ray * distance;
        const float2 uv = (p.xy + WindDir * CloudSettings.x) / CoverageScale;
        const float weather = tex2Dlod(CoverageTex, float4(uv * 0.08 + 0.31, 0.0, 6.0)).r * 2.0 - 1.0;
        const float cover = saturate(CloudSettings.y * 2.75 * (1.0 + 0.45 * weather));
        const float2 shape = float2(Base + Thickness * 0.1 * (0.5 - 0.5 * weather), Thickness * (1.0 + 0.25 * weather));
        float crease, soft;
        const float d = Density(p, cover, shape, true, crease, soft);
        if (d > 0.01)
        {
            firstHit = min(firstHit, distance);
            // FusionFix's two-step reflection budget, with the same three-octave multiple scattering.
            float lightDepth = 0.0;
            float lightStep = Thickness * 0.25;
            float3 q = p;
            [loop]
            for (float j = 0.0; j < 1.5; j += 1.0)
            {
                q += LightDir * lightStep;
                float unusedCrease, unusedSoft;
                lightDepth += Density(q, cover, shape, false, unusedCrease, unusedSoft) * lightStep;
                lightStep *= 2.0;
            }
            const float tau = lightDepth * Sigma * LightAbsorption;
            const float direct = exp(-tau);
            float sun = lerp(0.25, 1.0, (direct + 0.5 * exp(-0.5 * tau) + 0.25 * exp(-0.25 * tau)) / 1.75);
            sun *= (1.0 - powderView * exp(-120.0 * d * Sigma)) * (1.0 - 0.9 * crease * crease);
            const float stepTransmittance = exp(-d * lerp(1.0 - Translucency, 1.0, d) * Sigma * stepLength);
            const float weight = transmittance * (1.0 - stepTransmittance);
            const float h = saturate((p.z - Base) / Thickness);
            const float thin = saturate(1.0 - soft);
            sunSum += weight * sun;
            shadeSum += weight * (1.0 - sun) * (0.65 + 0.65 * sqrt(h)) * (1.0 - 0.6 * crease * crease);
            silver += weight * sun * thin * thin;
            glow += weight * direct;
            transmittance *= stepTransmittance;
            if (transmittance < 0.01)
                break;
        }
        distance += stepLength;
    }

    const float cover = 1.0 - transmittance;
    // Use the map sky's color as the illumination input in place of GTA IV's weather and timecycle, with a subtle
    // moonlit floor matched to the sky pass's color space (linear for SRGBWriteEnable=true skybox, sRGB for sky.fx)
    // so pitch-black starry skies show the same moody night clouds as cubemap skies.
    const float skyLuma = dot(sky.rgb, float3(0.2126, 0.7152, 0.0722));
    const float3 nightFloor = RayX.w > 0.5 ? float3(0.008, 0.010, 0.014) : float3(0.09, 0.10, 0.12);
    const float3 lit = max(lerp(skyLuma.xxx, sky.rgb, 0.32) * 1.8, nightFloor);
    const float3 shade = lit * 0.55;
    const float lobe2 = exp(2.0 * (cosTheta - 1.0));
    const float lobe4 = lobe2 * lobe2;
    const float forward = lobe4 * lobe4 + 0.3 * lobe2;
    const float towardsSun = max(cosTheta, 0.0);
    const float3 cloud = shade * shadeSum + lit * (sunSum + 0.35 * towardsSun * towardsSun * silver + 0.25 * forward * glow);
    const float haze = exp(-firstHit / 25000.0) * smoothstep(0.04, 0.12, ray.z) * CloudSettings.z;
    if (overlay)
        return float4(saturate(cloud / max(cover, 1e-3)), saturate(cover * haze));
    return float4(saturate(sky.rgb + (cloud - sky.rgb * cover) * haze), sky.a);
}

float4 VolumetricCloudsOverlay(float2 pixel : VPOS) : COLOR0
{
    return VolumetricClouds(float4(0, 0, 0, 0), pixel);
}
