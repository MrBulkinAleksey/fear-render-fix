// Six cosine lobes per probe. Update 1/16 of the toroidal grid each frame.
float3 ProbeAxis(uint face)
{
    float3 axis = 0;
    axis[face / 2] = (face & 1) ? -1 : 1;
    return axis;
}

[numthreads(64, 1, 1)]
void UpdateProbes(uint3 id : SV_DispatchThreadID)
{
    uint face = id.x % 6;
    int3 centre = int3(floor(Eye() / 160));
    int3 first = centre - GridHalf;
    int3 cell = first + CellCoord((id.x / 6) * 16 + ((frame - uint(first.x)) & 15));
    uint addr = ProbeBase + (CellIndex(cell) * 6 + face) * 32;
    uint key = WorldKey(cell, face);
    uint seed = Hash(key ^ Hash(frame));
    float3 axis = ProbeAxis(face);
    float3 tangent = ProbeAxis((face + 2) % 6);
    RayDesc ray;
    ray.Origin = float3(cell) * 160;
    ray.TMin = 1;
    ray.TMax = min(bounceReach, 900.0);
    float u = Random(seed);
    ray.Direction = Hemisphere(axis, tangent, cross(axis, tangent), float2(u, Random(seed)));
    float hit;
    float unusedOpacity;
    float3 unusedMotion;
    float3 light = HitRadiance(ray, Eye(), false, 0.4, hit, unusedMotion, unusedOpacity);
    float depth = hit < 0 ? ray.TMax : hit;
    float4 sampleValue = float4(min(light, 16), depth);
    uint4 meta = lampState.Load4(addr + 16);
    float a = historyValid && meta.x == key && frame - meta.y <= 32 ? 0.25 : 1;
    float4 value = lerp(asfloat(lampState.Load4(addr)), sampleValue, a);
    float second = lerp(asfloat(meta.z), depth * depth, a);
    lampState.Store4(addr, asuint(value));
    lampState.Store4(addr + 16, uint4(key, frame, asuint(second), 0));
}

uint MajorFace(float3 dir)
{
    float3 v = abs(dir);
    uint i = v.x > v.y ? 0 : 1;
    if (v.z > v[i]) i = 2;
    return 2 * i + (dir[i] < 0 ? 1u : 0u);
}

float3 ProbeLight(float3 world, float3 normal, float3 localLight)
{
    float3 pos = (world + normal * 6) / 160;
    float3 sum = 0;
    float weight = 0;
    [loop] for (uint i = 0; i < 8; ++i) {
        int3 offset = int3(i & 1, (i >> 1) & 1, i >> 2);
        int3 cell = int3(floor(pos)) + offset;
        float3 delta = (pos - cell) * 160;
        float dist = max(length(delta), 0.01);
        uint face = MajorFace(delta);
        uint addr = ProbeBase + (CellIndex(cell) * 6 + face) * 32;
        uint4 meta = lampState.Load4(addr + 16);
        if (meta.x != WorldKey(cell, face) || !meta.y || frame - meta.y > 32) continue;
        float4 value = asfloat(lampState.Load4(addr));
        float variance = max(4, asfloat(meta.z) - value.w * value.w);
        float excess = max(0, dist - value.w);
        float visibility = variance / (variance + excess * excess);
        float3 w = 1 - abs(frac(pos) - offset);
        float k = w.x * w.y * w.z * visibility * visibility * visibility * saturate(-dot(delta, normal) / dist);
        sum += k * value.rgb;
        weight += k;
    }
    return lerp(localLight, min(sum / max(weight, 0.001), localLight * 2 + 0.12), 0.35 * saturate(weight * 4));
}
