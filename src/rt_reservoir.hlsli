// Merge a fresh extra-lamp draw with the previous frame's cell and one neighbour.
// Re-evaluate the target at this hit. Visibility is always traced after selection.
void ReuseLamp(float3 world, float3 normal, uint2 excluded, inout uint state,
    inout uint chosen, inout float score, inout float falloff, inout float total)
{
    int3 cell = int3(floor(world / 24));
    uint side = uint(dot(normal, float3(1, 2, 4)) * 8 + 64);
    uint key = WorldKey(cell, side);
    float count = 1;
    if (wantReflection ? reflectionHistoryValid : historyValid) {
        [loop] for (uint j = 0; j < 2; ++j) {
            int3 offset = 0;
            offset[frame % 3] = (frame & 1) ? 1 : -1;
            uint tag = j ? WorldKey(cell + offset, side) : key;
            uint addr = ReservoirBase + ((1 - parity) * 65536 + (tag & 65535)) * 16;
            uint4 old = lampState.Load4(addr);
            uint i = old.z & 255;
            if (old.x + 1 != frame || old.y != tag || i >= lightCount || any(excluded == i)) continue;
            PointLight light = lights[i];
            if (!light.slot || (light.flags & LightFill) ||
                (Hash(light.slot ^ Hash(light.generation)) >> 8) != (old.z >> 8)) continue;
            float atten;
            float target = LampBound(i, world, normal, atten);
            if (target <= 0 || !SpotCovers(light, world) || LampDark(light)) continue;
            float m = min(4.0, float(old.w >> 16));
            float w = min(target * f16tof32(old.w & 65535), 3 * total / count) * m;
            total += w;
            count += m;
            if (Random(state) * total < w) {
                chosen = i;
                score = target;
                falloff = atten;
            }
        }
    }
    total /= count;
    PointLight selected = lights[chosen];
    if (!selected.slot) return;
    uint address = ReservoirBase + (parity * 65536 + (key & 65535)) * 16;
    uint prior;
    lampState.InterlockedExchange(address, frame, prior);
    if (prior != frame) {
        uint identity = Hash(selected.slot ^ Hash(selected.generation)) & 0xffffff00u;
        uint packed = (uint(count) << 16) | f32tof16(min(total / score, 256.0));
        lampState.Store3(address + 4, uint3(key, identity | chosen, packed));
    }
}
