// A bounded highlight shoulder for estimating incoming radiance from the game's LDR buffers.
// Scale RGB together to retain saturated emitter colours. The brightest samples can reach four times LDR white.
float3 ExpandRadiance(float3 color, float knee)
{
    const float peak = max(color.r, max(color.g, color.b));
    const float highlight = saturate((peak - knee) / (1 - knee));
    return color / (1 - 0.75 * highlight);
}

// The lit LDR scene as light (an inverse of a Reinhard curve with its white at 1.04): mid tones stay close to the
// squared colour, a saturated pixel stands for light up to 25 times white, as a lamp or a lit screen is in reality.
// CompressLinear is the exact inverse, so PackHdr(UnpackHdr(c)) gives c back and light added in between rolls off
// smoothly instead of clipping.
float3 ExpandLinear(float3 value)
{
    value = saturate(value);
    return value / (1.04 - value);
}

float3 CompressLinear(float3 light)
{
    light = max(light, 0);
    return 1.04 * light / (1 + light);
}

float3 UnpackHdr(float3 display)
{
    return ExpandLinear(display * display);
}

// Hue-preserving HDR unpack: expands by the brightest channel so it inverts peak-based LDR rolloff
// (screen_reflections.hlsl). Per-channel UnpackHdr pushes a warm highlight's red channel toward 1.04 ahead of green
// and blue, turning its edge into a saturated orange rim once scaled back by peak on rough receivers.
float3 UnpackHdrHue(float3 display)
{
    const float3 squared = saturate(display * display);
    const float peak = max(squared.r, max(squared.g, squared.b));
    return squared / (1.04 - peak);
}

float3 PackHdr(float3 light)
{
    return sqrt(CompressLinear(light));
}

// From the specular map's gloss (alpha) and its level, linear: a dim specular is not glossy whatever its alpha. Many
// of FEAR's specular maps are DXT1 without alpha, which reads 1: a concrete wall and a dark wooden shelf came out as
// mirrors (0.1). Sikkmod's own roughness falls with the level likewise
float MaterialRoughness(float3 specular, float gloss)
{
    const float fromGloss = lerp(0.94, 0.10, saturate(gloss));
    const float fromLevel = lerp(0.94, 0.10, saturate(max(specular.r, max(specular.g, specular.b)) * 2));
    return max(fromGloss, fromLevel);
}

// A reflection fades out over these roughnesses: sharp as the reflections are (ScreenReflectionsBlur 0), a rough
// surface showed a crisp image of a bright doorway where a real one spreads it into a faint glow
// (0.85 left 14 % at the default material's 0.815: a cardboard box still showed a corridor in a dark scene)
static const float ReflectionFadeStart = 0.7, ReflectionFadeEnd = 0.8;
