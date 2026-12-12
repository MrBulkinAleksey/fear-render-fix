RWTexture2D<float4> fogField : register(u21);

// Single scattering in FEAR world units. Shadow the strongest lamp at each sample.
[numthreads(8, 8, 1)]
void Fog(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy * 4 >= renderSize)) return;
    bool valid;
    float3 eye = Eye();
    float3 delta = WorldAt(int2(id.xy * 4 + 2), valid) - eye;
    float distance = length(delta);
    float3 sum = 0;
    float trans = 1;
    if (valid && distance > 1) {
        uint steps = pressure > 0.6 ? 4 : 8;
        float stride = min(distance, 1600.0) / steps;
        float extinction = exp(-stride * 0.00009);
        [loop] for (uint j = 0; j < steps; ++j) {
            float3 pos = eye + delta / distance * ((j + 0.5) * stride);
            uint grid = GridAddress(pos);
            float peak = 0;
            uint best = 0;
            float3 radiance = 0;
            [loop] for (uint i = NextLight(grid, 0); i < lightCount; i = NextLight(grid, i + 1)) {
                PointLight light = lights[i];
                float3 d = light.position - pos;
                float r = length(d);
                float fade = 1 - r * light.inverseRadius;
                if (fade <= 0 || r < 2 || (light.flags & LightFill) || LampDark(light) || !SpotCovers(light, pos)) continue;
                float3 c = ProjectedColor(light, pos) * fade * fade;
                if (RadiancePeak(c) > peak) {
                    peak = RadiancePeak(c);
                    best = i;
                    radiance = c;
                }
            }
            if (peak > 0.0001) {
                RayDesc ray;
                ray.Origin = pos;
                float3 d = lights[best].position - pos;
                ray.Direction = normalize(d);
                ray.TMin = 0.1;
                ray.TMax = length(d) - 1;
                if (TraceAny(ray, best < 6 ? (1u << best) : WorldRays) < 0)
                    sum += min(radiance, 4) * trans * (1 - extinction);
            }
            trans *= extinction;
        }
    }
    fogField[id.xy] = float4(sum, trans);
}

// Small luminous cores clipped by the nearest opaque intersection.
float3 LampCores(RayDesc ray, inout float hit)
{
    float3 result = 0;
    float end = hit > 0 ? hit : ray.TMax;
    [loop] for (uint i = 0; i < lightCount; ++i) {
        float3 v = lights[i].position - ray.Origin;
        float t = dot(v, ray.Direction);
        if (t <= max(8.0, ray.TMin) || t >= end || (lights[i].flags & LightFill)) continue;
        float3 offset = v - ray.Direction * t;
        float coverage = 1 - dot(offset, offset) / 25;
        if (coverage <= 0 || LampDark(lights[i]) || !SpotCovers(lights[i], ray.Origin)) continue;
        result += min(lights[i].color, 4) * coverage * coverage;
        end = t;
        hit = t;
    }
    return result;
}

float SkyNoise(float2 pos)
{
    int2 cell = int2(floor(pos));
    float2 f = smoothstep(0, 1, frac(pos));
    float sum = 0;
    [unroll] for (int j = 0; j < 4; ++j) {
        int2 d = int2(j & 1, j >> 1);
        float2 w = 1 - abs(f - d);
        uint seed = WorldKey(int3(cell + d, 0), 0);
        sum += w.x * w.y * Random(seed);
    }
    return sum;
}

// Low-frequency approximation of the sky pass for off-screen rays.
float3 CloudMiss(float3 dir)
{
    if (dir.y < 0.05 || skySettings.z <= 0) return 0;
    float trans = 1;
    [unroll] for (int j = 0; j < 6; ++j) {
        float h = (j + 0.5) / 6;
        float2 pos = dir.xz * ((600 + 1200 * h) / dir.y) + float2(0.9293, 0.3697) * skySettings.x;
        float density = SkyNoise(pos / 1600) * 0.8 + SkyNoise(pos / 350 + skySettings.w) * 0.2;
        trans *= 1 - saturate((density + skySettings.y - 0.82 - abs(h - 0.5) * 0.35) * 3);
    }
    return float3(0.008, 0.010, 0.014) * ((1 - trans) * skySettings.z * smoothstep(0.05, 0.14, dir.y));
}
