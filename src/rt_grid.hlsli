// Layout after the shadow mask in rt_server.hpp. FEAR uses Y for height.
static const uint GridBase = GainOffset + 256 + 384 * 256 * 16;
static const uint ProbeBase = GridBase + 2048 * 32;
static const uint ReservoirBase = ProbeBase + 2048 * 6 * 32;
static const int3 GridHalf = int3(8, 4, 8);

uint CellIndex(int3 cell)
{
    return uint(cell.x & 15) + uint(cell.y & 7) * 16 + uint(cell.z & 15) * 128;
}

int3 CellCoord(uint index)
{
    return int3(index & 15, (index >> 4) & 7, index >> 7);
}

[numthreads(64, 1, 1)]
void BuildGrid(uint3 id : SV_DispatchThreadID)
{
    const float3 centre = (floor(Eye() / 300) + CellCoord(id.x) - GridHalf + 0.5) * 300;
    [loop] for (uint word = 0; word * 32 < lightCount; ++word) {
        uint bits = 0;
        [loop] for (uint i = word * 32; i < min(lightCount, word * 32 + 32); ++i) {
            float3 d = max(abs(lights[i].position - centre) - 150, 0);
            float radius = max(65.0, rcp(max(lights[i].inverseRadius, 1e-8)));
            if (dot(d, d) <= radius * radius) bits |= 1u << (i & 31);
        }
        lampState.Store(GridBase + id.x * 32 + word * 4, bits);
    }
}

uint GridAddress(float3 world)
{
    int3 cell = int3(floor(world / 300) - floor(Eye() / 300)) + GridHalf;
    return (effects & 1) && all(cell >= 0) && all(cell < GridHalf * 2) ? GridBase + CellIndex(cell) * 32 : 0;
}

uint NextLight(uint addr, uint i)
{
    if (!addr) return i;
    [loop] while (i < lightCount) {
        uint bits = lampState.Load(addr + (i >> 5) * 4) & (0xffffffffu << (i & 31));
        if (bits) return (i & ~31u) + uint(firstbitlow(bits));
        i = (i & ~31u) + 32;
    }
    return lightCount;
}

uint WorldKey(int3 cell, uint tag)
{
    return Hash(asuint(cell.x) * 73856093u ^ asuint(cell.y) * 19349663u ^ asuint(cell.z) * 83492791u ^
        Hash(sceneEpoch + tag * 65537u));
}
