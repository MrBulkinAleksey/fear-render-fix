// DXR scene gathering and shared-memory payload export.
void RtUseAmbientCutout(rt_scene::Instance& instance)
{
    if (!instance.hasUv || instance.alphaTexture) return;
    const auto* range = RtMaterialFor(instance);
    if (!range || !range->alphaTexture) return;
    instance.alphaTexture = range->alphaTexture;
    instance.alphaRef = range->alphaRef;
    static unsigned logged = 0;
    if (logged < 16 && !rtLink.sent.contains(rt_scene::GeometryKey(instance))) {
        Log("status stage=rt-ambient-cutout texture=%u reference=%u triangles=%u", instance.alphaTexture,
            instance.alphaRef, instance.triangleCount);
        ++logged;
    }
}

// pose: a character's, whose geometry is skinned each time (its emitters, from the unposed mesh, are left out)
void QueueRtMaterial(const rt_scene::Instance& instance, std::uint64_t key, const rt_scene::Store& store, bool pose = false)
{
    if (!instance.hasUv || (!rtBounce && !rtReflections && !rtLampLight && rtView != 4 && rtView != 5)) return;
    const auto* range = RtMaterialFor(instance);
    if (!range) return;
    const auto& material = range->material;
    if (!material.diffuse && !material.emissive) return;
    const auto bound = rtLink.boundMaterials.find(key);
    if (bound != rtLink.boundMaterials.end() && bound->second == material) return;
    const bool emissiveChanged = bound == rtLink.boundMaterials.end() || bound->second.emissive != material.emissive;
    const auto start = rtLink.materialPayload.size();
    const auto bytes = std::size_t(instance.triangleCount) * 24;
    if (start + sizeof(rt_link::MaterialRecord) + bytes > rt_link::MaterialBytes ||
        (material.emissive && !QueueRtTexture(material.emissive)) || (material.diffuse && !QueueRtTexture(material.diffuse)) ||
        (material.specular && !QueueRtTexture(material.specular)) ||
        !rt_scene::ExtractUvs(store, instance, rtLink.uvs)) return;
    const rt_link::MaterialRecord record{key, material.diffuse, material.emissive, instance.triangleCount, material.ambient,
        material.specular, 0};
    rtLink.materialPayload.resize(start + sizeof(record) + bytes);
    auto* output = rtLink.materialPayload.data() + start;
    std::memcpy(output, &record, sizeof(record));
    std::memcpy(output + sizeof(record), rtLink.uvs.data(), bytes);
    rtLink.boundMaterials[key] = material;
    if (emissiveChanged && !pose) CacheRtEmitters(instance, key, store, material.emissive);
}

[[maybe_unused]] HANDLE RtSceneMapping()
{
    if (!buffer_census::copyBuffers || rtLink.failed) return nullptr;
    if (!rtLink.mapping) {
        rtLink.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(rt_link::Size), nullptr);
        rtLink.view = rtLink.mapping ? static_cast<std::uint8_t*>(MapViewOfFile(rtLink.mapping, FILE_MAP_WRITE, 0, 0, rt_link::Size))
                                     : nullptr;
        if (!rtLink.view) {
            Log("error stage=rt-link-mapping code=%lu", GetLastError());
            if (rtLink.mapping) CloseHandle(rtLink.mapping);
            rtLink.mapping = nullptr;
            rtLink.failed = true;
            return nullptr;
        }
        auto& header = *reinterpret_cast<rt_link::Header*>(rtLink.view);
        header.magic = rt_link::Magic;
        header.version = rt_link::Version;
        header.epoch = rtLink.epoch;
        Log("status stage=rt-link-mapping mb=%.1f", double(rt_link::Size) / 1048576.0);
    }
    return rtLink.mapping;
}

// An engine lamp as the rays take one: no projector image until the game draws it (rt_trace.hlsl ProjectedColor then
// gives a spot a soft cone and a cube its plain colour). A spot's projector maps its cone, full angles across and up,
// onto 0 to 1 along its rotation's x and y with (0, 0, 1) its direction
rt_link::Light EngineLight(const light_scan::EngineLamp& lamp)
{
    rt_link::Light light{};
    std::copy_n(lamp.position, 3, light.position);
    light.inverseRadius = 1.0f / lamp.radius;
    std::copy_n(lamp.color, 3, light.color);
    light.type = lamp.type;
    light.flags = lamp.fill ? rt_link::LightFill : 0;
    const auto turn = [&](const std::array<float, 3>& v) {
        const float x = lamp.rotation[0], y = lamp.rotation[1], z = lamp.rotation[2], w = lamp.rotation[3];
        const float tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
        return std::array<float, 3>{v[0] + w * tx + (y * tz - z * ty), v[1] + w * ty + (z * tx - x * tz), v[2] + w * tz + (x * ty - y * tx)};
    };
    const auto right = turn({1, 0, 0}), up = turn({0, 1, 0}), forward = turn({0, 0, 1});
    const auto row = [&](float (&out)[4], const std::array<float, 3>& axis) {
        out[0] = axis[0];
        out[1] = axis[1];
        out[2] = axis[2];
        out[3] = -(axis[0] * lamp.position[0] + axis[1] * lamp.position[1] + axis[2] * lamp.position[2]);
    };
    if (lamp.type == rt_link::Spot) {
        const float across = 0.5f / std::tan(std::clamp(lamp.cone[0], 0.1f, 3.0f) * 0.5f);
        const float upward = 0.5f / std::tan(std::clamp(lamp.cone[1], 0.1f, 3.0f) * 0.5f);
        std::array<float, 3> u{}, v{};
        for (unsigned i = 0; i < 3; ++i) {
            u[i] = across * right[i] + 0.5f * forward[i];
            v[i] = -upward * up[i] + 0.5f * forward[i];
        }
        row(light.projection[0], u);
        row(light.projection[1], v);
        row(light.projection[2], forward);
        row(light.projection[3], forward);
        row(light.nearPlane, forward);
    } else {
        row(light.projection[0], right);
        row(light.projection[1], up);
        row(light.projection[2], forward);
        light.projection[3][3] = 1;
    }
    return light;
}

// The engine lamp reader's latest list into the registry: a lamp the registry knows from the game's draws (same kind,
// within 2 units, any radius: the game draws one lamp at several radii) is left to them; the others are kept lamps
// from the start of the level, followed when they move and dropped when they go
void SyncEngineLights(ULONGLONG now)
{
    auto& registry = rtLink.levelLights;
    if (rtLink.engineEpoch != rtLink.epoch) {
        rtLink.engineEpoch = rtLink.epoch;
        light_scan::engine::censusWanted.store(true, std::memory_order_relaxed);
    }
    const unsigned generation = light_scan::engine::generation.load(std::memory_order_acquire);
    if (generation == rtLink.engineGeneration) return;
    rtLink.engineGeneration = generation;
    std::vector<light_scan::EngineLamp> lamps;
    {
        std::lock_guard lock(light_scan::engine::mutex);
        lamps = light_scan::engine::lamps;
    }
    const auto sameSpot = [](const float* a, const float* b) {
        return std::abs(a[0] - b[0]) < 2 && std::abs(a[1] - b[1]) < 2 && std::abs(a[2] - b[2]) < 2;
    };
    std::vector<bool> touched(registry.size(), false);
    for (const auto& lamp : lamps) {
        bool drawn = false;
        std::ptrdiff_t own = -1;
        for (std::size_t j = 0; j < registry.size(); ++j) {
            const auto& entry = registry[j];
            // A fill lamp is never drawn: one beside a drawn point lamp is a light of its own
            if (entry.light.type != lamp.type || bool(entry.light.flags & rt_link::LightFill) != lamp.fill ||
                !sameSpot(entry.light.position, lamp.position)) continue;
            if (!entry.engine) drawn = true;
            else if (std::abs(1.0f / entry.light.inverseRadius - lamp.radius) < 1) own = std::ptrdiff_t(j);
        }
        if (drawn) continue;
        auto light = EngineLight(lamp);
        if (own >= 0) {
            auto& entry = registry[std::size_t(own)];
            light.slot = entry.slot;
            light.generation = entry.generation;
            entry.light = light;
            entry.lastSeen = now;
            touched[std::size_t(own)] = true;
            continue;
        }
        std::uint32_t slot = 0;
        if (!rtLink.freeLightSlots.empty()) {
            slot = rtLink.freeLightSlots.back();
            rtLink.freeLightSlots.pop_back();
        } else if (rtLink.nextLightSlot <= rt_link::LightSlots) {
            slot = rtLink.nextLightSlot++;
        } else {
            continue;
        }
        light.slot = slot;
        light.generation = ++rtLink.lightGeneration;
        RtLink::LevelLight entry{light, slot, light.generation, now - 1000, now, 0, 3, false};
        entry.engine = true;
        registry.push_back(entry);
        touched.push_back(true);
    }
    // Engine lamps no longer in the list (gone with their object, or now drawn: the draws' entry has them)
    for (std::size_t j = registry.size(); j-- > 0;) {
        if (!registry[j].engine || touched[j]) continue;
        rtLink.freeLightSlots.push_back(registry[j].slot);
        registry.erase(registry.begin() + std::ptrdiff_t(j));
    }
}

// The frame's lamps into the level registry, and the lamps for the rays into candidates: first those the game drew
// this frame (LightDrawn), then, for traced lighting, the kept lamps whose reach comes within LightRadius of the eye and the
// moving or brief ones for a few seconds after their last draw, fading. Gives how many of the drawn ones, first in the
// list, may have traced shadows: excludes the flashlight and sources whose position changes abruptly.
std::size_t UpdateLevelLights(std::vector<rt_link::Light>& candidates, const double* eye)
{
    auto& registry = rtLink.levelLights;
    const auto frame = ++rtLink.lightFrame;
    const ULONGLONG now = GetTickCount64();
    constexpr ULONGLONG hold = 1000, expire = 3000;
    const bool useLampRegistry = rtLampLight || rtBounce || rtView == 4;
    if (useLampRegistry) {
        light_scan::engine::Start();
        SyncEngineLights(now);
    }
    std::erase_if(registry, [&](const auto& entry) {
        if (entry.Kept() || now - entry.lastSeen < expire) return false;
        rtLink.freeLightSlots.push_back(entry.slot);
        return true;
    });

    // PointFill shares the point-light type, but has no individual draw.
    // A regular lamp at the same position must never claim its registry slot.
    const auto matchesDrawType = [](const rt_link::Light& known, const rt_link::Light& drawn) {
        return !(known.flags & rt_link::LightFill) && known.type == drawn.type;
    };

    // Match exact placements first so adjacent bulbs keep distinct slots.
    // Then follow moving lamps before allocating new slots. A swinging lamp
    // can travel more than 32 units per frame at 17 fps.
    std::vector<std::ptrdiff_t> matched(rtFrameLights.size(), -1);
    for (std::size_t i = 0; i < rtFrameLights.size(); ++i) {
        const auto& light = rtFrameLights[i];
        const std::array position{light.position[0], light.position[1], light.position[2]};
        for (std::size_t j = 0; j < registry.size(); ++j) {
            if (registry[j].lastFrame == frame || !matchesDrawType(registry[j].light, light) ||
                !SameRayTracedLight(registry[j].light, position, light.inverseRadius)) continue;
            registry[j].lastFrame = frame;
            matched[i] = std::ptrdiff_t(j);
            break;
        }
    }
    for (std::size_t i = 0; i < rtFrameLights.size(); ++i) {
        if (matched[i] >= 0) continue;
        const auto& light = rtFrameLights[i];
        // A lamp in the very place with another radius than its last draw is the same lamp too (a flickering lamp's
        // radius changes from frame to frame: each radius made an entry, ten of one lamp, kept and voted dark)
        float best = 96.0f * 96.0f;
        for (std::size_t j = 0; j < registry.size(); ++j) {
            const auto& entry = registry[j];
            if (entry.lastFrame == frame || entry.lastFrame + 3 < frame || !matchesDrawType(entry.light, light)) continue;
            float distance = 0;
            for (unsigned axis = 0; axis < 3; ++axis) {
                const float offset = entry.light.position[axis] - light.position[axis];
                distance += offset * offset;
            }
            if (distance > 1.0f && std::abs(entry.light.inverseRadius - light.inverseRadius) > light.inverseRadius * 0.01f)
                continue;
            if (distance < best) {
                best = distance;
                matched[i] = std::ptrdiff_t(j);
            }
        }
        if (matched[i] >= 0) {
            auto& entry = registry[std::size_t(matched[i])];
            entry.lastFrame = frame;
            if (best > 1.0f) {
                if (!entry.moving) ++rtLink.lightsMoved;
                entry.moving = true;
                entry.lastMoved = now;
            }
        }
    }
    for (std::size_t i = 0; i < rtFrameLights.size(); ++i) {
        auto light = rtFrameLights[i];
        if (matched[i] < 0) {
            std::uint32_t slot = 0;
            if (!rtLink.freeLightSlots.empty()) {
                slot = rtLink.freeLightSlots.back();
                rtLink.freeLightSlots.pop_back();
            } else if (rtLink.nextLightSlot <= rt_link::LightSlots) {
                slot = rtLink.nextLightSlot++;
            } else {
                // All slots taken: the lamp drawn longest ago gives up its own
                const auto oldest = std::min_element(registry.begin(), registry.end(),
                    [](const auto& a, const auto& b) { return a.lastSeen < b.lastSeen; });
                if (oldest == registry.end() || oldest->lastFrame == frame) {
                    light.flags = rt_link::LightDrawn;
                    candidates.push_back(light);
                    continue;
                }
                slot = oldest->slot;
                // Keep the indices already matched pointing at their entries
                const auto removed = std::ptrdiff_t(oldest - registry.begin());
                registry.erase(oldest);
                for (auto& index : matched)
                    if (index > removed) --index;
            }
            rt_link::Light none{};
            registry.push_back({none, slot, ++rtLink.lightGeneration, now, now, 0, 0, false});
            matched[i] = std::ptrdiff_t(registry.size() - 1);
        }
        auto& entry = registry[std::size_t(matched[i])];
        // A spot or cube lamp's image is read once; a later draw without it keeps the one known
        if (!light.texture && entry.light.type == light.type) light.texture = entry.light.texture;
        light.slot = entry.slot;
        light.generation = entry.generation;
        light.flags = rt_link::LightDrawn;
        if (entry.frames && now - entry.lastSeen <= 100) {
            float distance2 = 0, direction = 0;
            std::array<float, 3> travel{};
            for (unsigned axis = 0; axis < 3; ++axis) {
                travel[axis] = light.position[axis] - entry.light.position[axis];
                distance2 += travel[axis] * travel[axis];
                direction += travel[axis] * entry.travel[axis];
            }
            // Scripted fire lights jump around their flame. A previous frame's depth cube can cut most of the
            // current light when its origin moves across the rim of a barrel.
            if (distance2 >= 12.0f * 12.0f || (distance2 >= 4.0f * 4.0f && direction <= -16.0f)) {
                if (now >= entry.unstableShadowUntil) {
                    static unsigned logged = 0;
                    if (logged < 16) {
                        Log("status stage=rt-unstable-shadow world=%.1f,%.1f,%.1f step=%.1f", light.position[0], light.position[1],
                            light.position[2], std::sqrt(distance2));
                        ++logged;
                    }
                }
                entry.unstableShadowUntil = now + 1500;
            }
            entry.travel = travel;
        } else {
            entry.travel = {};
        }
        if (now < entry.unstableShadowUntil) light.flags |= rt_link::LightUnstableShadow;
        entry.light = light;
        entry.lastSeen = now;
        entry.lastFrame = frame;
        ++entry.frames;
        entry.engine = false;
        // A lamp that stopped swinging and stayed put for two seconds is kept again where it hangs
        if (entry.moving && now - entry.lastMoved >= 2000) entry.moving = false;
        candidates.push_back(light);
    }
    const std::size_t drawn = candidates.size();
    // The flashlight's previous shadow position can lie inside a wall. It uses the game's own shadow and the
    // screen-space pass. Keep the shadow-eligible lamps in the prefix the helper uses to build the atlas.
    const auto shadowEligible = [&](const rt_link::Light& light) {
        if (light.flags & rt_link::LightUnstableShadow) return false;
        if (!eye) return true;
        double sum = 0;
        for (unsigned axis = 0; axis < 3; ++axis) {
            const double offset = light.position[axis] - eye[axis];
            sum += offset * offset;
        }
        return sum >= 64.0 * 64.0;
    };
    const auto shadowed = std::size_t(std::stable_partition(candidates.begin(), candidates.begin() + std::ptrdiff_t(drawn),
        shadowEligible) - candidates.begin());

    rtLink.lightsKept = 0;
    for (const auto& entry : registry) {
        if (entry.Kept()) ++rtLink.lightsKept;
        if (!useLampRegistry || !eye || entry.lastFrame == frame) continue;
        auto light = entry.light;
        light.flags &= rt_link::LightFill;
        if (entry.Kept()) {
            double distance = 0;
            for (unsigned axis = 0; axis < 3; ++axis) {
                const double offset = light.position[axis] - eye[axis];
                distance += offset * offset;
            }
            const double reach = rtLightRadius + 1.0 / light.inverseRadius;
            if (distance > reach * reach) continue;
        } else {
            const auto age = now - entry.lastSeen;
            if (entry.lastSeen - entry.firstSeen < 125 || age >= expire) continue;
            const float strength = age <= hold ? 1.0f : float(expire - age) / float(expire - hold);
            for (auto& channel : light.color) channel *= strength;
        }
        candidates.push_back(light);
    }
    // Only rt_link::MaxLights go: the drawn ones first, then the kept ones whose reach comes nearest the eye (the engine's
    // lamps add a hundred or more over a level)
    if (eye)
        std::sort(candidates.begin() + std::ptrdiff_t(drawn), candidates.end(), [&](const auto& a, const auto& b) {
            const auto reach = [&](const rt_link::Light& light) {
                double sum = 0;
                for (unsigned axis = 0; axis < 3; ++axis) sum += (light.position[axis] - eye[axis]) * (light.position[axis] - eye[axis]);
                return std::sqrt(sum) - 1.0 / light.inverseRadius;
            };
            return reach(a) < reach(b);
        });
    return shadowed;
}

// The memory search for the engine's own lamp list (light_scan.hpp) with the kept lamps nearest the eye
bool StartLightScan()
{
    std::vector<const RtLink::LevelLight*> kept;
    for (const auto& entry : rtLink.levelLights)
        if (entry.Kept()) kept.push_back(&entry);
    if (rtLink.lastEyeKnown) {
        const auto distance = [](const RtLink::LevelLight* entry) {
            double sum = 0;
            for (unsigned i = 0; i < 3; ++i) {
                const double offset = entry->light.position[i] - rtLink.lastEye[i];
                sum += offset * offset;
            }
            return sum;
        };
        std::sort(kept.begin(), kept.end(), [&](const auto* a, const auto* b) { return distance(a) < distance(b); });
    }
    if (kept.size() > 48) kept.resize(48);
    std::vector<light_scan::Lamp> lamps;
    for (const auto* entry : kept) {
        light_scan::Lamp lamp{};
        std::copy_n(entry->light.position, 3, lamp.position);
        lamp.radius = 1.0f / entry->light.inverseRadius;
        std::copy_n(entry->light.color, 3, lamp.color);
        lamp.type = entry->light.type;
        for (unsigned axis = 0; axis < 2; ++axis) {
            const auto& row = entry->light.projection[2 + axis];
            const float length = std::sqrt(row[0] * row[0] + row[1] * row[1] + row[2] * row[2]);
            for (unsigned i = 0; i < 3; ++i) lamp.axes[axis][i] = length > 0 ? row[i] / length : 0.0f;
        }
        lamps.push_back(lamp);
    }
    // Our own copies of the lamps
    const auto range = [](const auto& container) {
        const auto begin = reinterpret_cast<std::uintptr_t>(container.data());
        return light_scan::Range{begin, begin + container.capacity() * sizeof(*container.data())};
    };
    std::vector<light_scan::Range> exclude{range(rtLink.levelLights), range(rtFrameLights), range(rtLink.lightCandidates),
        {reinterpret_cast<std::uintptr_t>(rtShadowLights.data()), reinterpret_cast<std::uintptr_t>(rtShadowLights.data() + rtShadowLights.size())}};
    const auto count = lamps.size();
    const bool started = light_scan::Start(std::move(lamps), std::move(exclude), Log);
    Log("status stage=light-scan-request lamps=%zu started=%d", count, started ? 1 : 0);
    return started;
}

// Once a frame: rt-light-scan from the bridge, or [RayTracing] LightScan once enough lamps are kept
void PollLightScan()
{
    const bool asked = light_scan::requested.exchange(false, std::memory_order_relaxed);
    const bool automatic = light_scan::autoScan && !light_scan::autoDone && rtLink.lightsKept >= 12;
    if (rtEnabled && (asked || automatic)) {
        if (automatic) light_scan::autoDone = true;
        StartLightScan();
    } else if (asked) {
        Log("status stage=light-scan-request started=0 reason=ray_tracing_off");
    }
    live_server::rtLightsKept.store(rtLink.lightsKept, std::memory_order_relaxed);
}

// The scene depth on the CPU, a quarter size and three frames late (a ring of system copies, read only once the GPU is
// done with them: no stall): a kept prop the game does not draw counts as gone only where this depth shows its place
// in sight. The game culls what walls and partitions hide, so the frame test alone dropped props behind them.
struct PropDepth {
    static constexpr unsigned Slots = 3, Divisor = 4;
    IDirect3DSurface9* reduced[Slots]{};
    IDirect3DSurface9* system[Slots]{};
    bool pending[Slots]{};
    std::uint64_t frame[Slots]{};
    fsr_live::Camera camera[Slots]{};
    float scale[Slots]{};
    UINT width = 0, height = 0;
    unsigned cursor = 0;
    bool failed = false;
    // The slot read this frame
    bool ready = false;
    std::uint64_t readyFrame = 0;
    fsr_live::Camera readyCamera{};
    float readyScale = 0;
    std::vector<std::uint32_t> texels;
    unsigned reads = 0, busy = 0;
};
PropDepth& propDepth = *new PropDepth;

void ReleasePropDepth()
{
    auto& d = propDepth;
    for (unsigned slot = 0; slot < PropDepth::Slots; ++slot) {
        if (d.reduced[slot]) IDirect3DSurface9_Release(d.reduced[slot]);
        if (d.system[slot]) IDirect3DSurface9_Release(d.system[slot]);
        d.reduced[slot] = d.system[slot] = nullptr;
        d.pending[slot] = false;
    }
    d.width = d.height = 0;
    d.ready = false;
}

// Before RtWritePayload: read the oldest copy if the GPU has finished it, then copy this frame's depth into its slot
[[maybe_unused]] void PropDepthStep(IDirect3DDevice9* device)
{
    auto& d = propDepth;
    d.ready = false;
    if (d.failed || !rtLink.view) return;
    const unsigned slot = d.cursor;
    if (d.pending[slot]) {
        D3DLOCKED_RECT locked{};
        const HRESULT result = IDirect3DSurface9_LockRect(d.system[slot], &locked, nullptr, D3DLOCK_READONLY | D3DLOCK_DONOTWAIT);
        if (result == D3DERR_WASSTILLDRAWING) {
            ++d.busy;
            return;
        }
        if (SUCCEEDED(result) && locked.pBits) {
            d.texels.resize(std::size_t(d.width) * d.height);
            for (UINT y = 0; y < d.height; ++y)
                std::memcpy(d.texels.data() + std::size_t(y) * d.width, static_cast<const char*>(locked.pBits) + std::size_t(y) * locked.Pitch,
                    std::size_t(d.width) * 4);
            IDirect3DSurface9_UnlockRect(d.system[slot]);
            d.ready = true;
            d.readyFrame = d.frame[slot];
            d.readyCamera = d.camera[slot];
            d.readyScale = d.scale[slot];
            ++d.reads;
        }
        d.pending[slot] = false;
    }
    if (!live.sceneDepthFresh || !live.sceneDepthSurface || live.clipDepthScale <= 0) return;
    fsr_live::Camera camera{};
    try {
        camera = fsr_live::RecoverCamera(live.camera);
    } catch (const std::runtime_error&) {
        return;
    }
    D3DSURFACE_DESC desc{};
    if (FAILED(IDirect3DSurface9_GetDesc(live.sceneDepthSurface, &desc)) || desc.Format != D3DFMT_A8R8G8B8) return;
    const UINT width = std::max(1u, desc.Width / PropDepth::Divisor), height = std::max(1u, desc.Height / PropDepth::Divisor);
    if (width != d.width || height != d.height) {
        ReleasePropDepth();
        for (unsigned i = 0; i < PropDepth::Slots; ++i) {
            if (FAILED(IDirect3DDevice9_CreateRenderTarget(device, width, height, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE,
                    &d.reduced[i], nullptr)) ||
                FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(device, width, height, desc.Format, D3DPOOL_SYSTEMMEM,
                    &d.system[i], nullptr))) {
                ReleasePropDepth();
                d.failed = true;
                Log("error stage=prop-depth-create size=%ux%u", width, height);
                return;
            }
        }
        d.width = width;
        d.height = height;
    }
    // Point taps: the packed depth must not be blended
    if (FAILED(original.StretchRect(device, live.sceneDepthSurface, nullptr, d.reduced[slot], nullptr, D3DTEXF_POINT)) ||
        FAILED(original.GetRenderTargetData(device, d.reduced[slot], d.system[slot]))) {
        static unsigned reported = 0;
        if (reported++ < 5) Log("error stage=prop-depth-copy");
        return;
    }
    d.pending[slot] = true;
    d.frame[slot] = rtLink.propFrame + 1; // the prop frame RtWritePayload is about to count
    d.camera[slot] = camera;
    d.scale[slot] = live.clipDepthScale;
    d.cursor = (slot + 1) % PropDepth::Slots;
}

// Whether a place was in sight in the frame the read back depth comes from: well in view then (within 15 m, inside
// the middle of the frame) and the depth around it not nearer than the place by more than an object's size. Known
// tells whether the depth there was read at all (a hidden place, not an empty one)
bool SightedInDepth(const std::array<float, 3>& at, bool& known)
{
    const auto& depth = propDepth;
    known = false;
    const auto& viewProjection = depth.readyCamera.viewProjection;
    double clip[4]{};
    for (unsigned row = 0; row < 4; ++row)
        clip[row] = viewProjection[row][0] * at[0] + viewProjection[row][1] * at[1] + viewProjection[row][2] * at[2] + viewProjection[row][3];
    const double w = clip[3];
    if (!(w > 50 && w < 1500 && std::abs(clip[0]) < 0.8 * w && std::abs(clip[1]) < 0.8 * w)) return false;
    const int cx = int((clip[0] / w * 0.5 + 0.5) * depth.width), cy = int((0.5 - clip[1] / w * 0.5) * depth.height);
    const double margin = 100 + 0.03 * w;
    for (int y = cy - 1; y <= cy + 1; ++y)
        for (int x = cx - 1; x <= cx + 1; ++x) {
            if (x < 0 || y < 0 || x >= int(depth.width) || y >= int(depth.height)) continue;
            const std::uint32_t texel = depth.texels[std::size_t(y) * depth.width + std::size_t(x)];
            // scene_view.hlsli ViewZ: dot(rgb, (1, 1/256, 1/65536)) * scale is clip Z
            const double z = ((texel >> 16 & 0xff) + (texel >> 8 & 0xff) / 256.0 + (texel & 0xff) / 65536.0) / 255.0 * depth.readyScale;
            if (z <= 0) continue;
            known = true;
            if ((z - depth.readyCamera.zIntercept) / depth.readyCamera.zFromW >= w - margin) return true;
        }
    return false;
}

// Send new geometry and the last frame's instances while the helper is between requests.
[[maybe_unused]] void RtWritePayload()
{
    if (!rtLink.view) return;
    auto& header = *reinterpret_cast<rt_link::Header*>(rtLink.view);
    if (header.state == rt_link::State::Unsupported || header.state == rt_link::State::Failed) return;
    auto& store = buffer_census::store;
    if (const auto erasures = store.Erasures(); erasures != rtLink.erasures) {
        // Buffers went (a level was unloaded): geometry built from them may be gone, start over
        rtLink.erasures = erasures;
        ++rtLink.epoch;
        ++rtLink.epochs;
        rtLink.sent.clear();
        rtLink.bodies.clear();
        rtLink.bodySerial = 0;
        rtLink.skinMeshes.clear();
        rtLink.level.clear();
        rtLink.alphaTextures.clear();
        rtLink.textures.clear();
        rtLink.materials.clear();
        rtLink.sentTextures.clear();
        rtLink.boundMaterials.clear();
        rtLink.emissiveGeometry.clear();
        rtLink.textureCacheBytes = 0;
        rtLink.levelLights.clear();
        rtLink.props.clear();
        rtLink.freeLightSlots.clear();
        rtLink.nextLightSlot = 1;
        for (auto& light : rtFrameLights) light.texture = 0;
    }

    constexpr std::size_t Budget = 4u << 20;
    rtLink.geometry.clear();
    rtLink.instances.clear();
    rtLink.texturePayload.clear();
    rtLink.materialPayload.clear();
    rtLink.emitterCandidates.clear();
    unsigned geometries = 0;
    const auto have = [&](const rt_scene::Instance& instance, std::uint64_t key) {
        if (rtLink.sent.contains(key)) return true;
        if (!rt_scene::Extract(store, instance, rtLink.positions, rtLink.indices)) return false;
        auto vertexCount = std::uint32_t(rtLink.positions.size() / 3);
        const auto triangleCount = std::uint32_t(rtLink.indices.size() / 3);
        // Alpha tested: its texture coordinates and its diffuse map's alpha go along, or it is sent solid
        const rt_scene::AlphaImage* alpha = nullptr;
        if (instance.alphaTexture) {
            const auto found = rtLink.alphaTextures.find(instance.alphaTexture);
            if (found != rtLink.alphaTextures.end() && found->second.readable && rt_scene::ExtractUvs(store, instance, rtLink.uvs))
                alpha = &found->second.image;
        }
        if (alpha) vertexCount |= rt_link::AlphaGeometry;
        const auto bytes = rt_link::RecordBytes(vertexCount, triangleCount, alpha ? alpha->width : 0, alpha ? alpha->height : 0);
        if (rtLink.geometry.size() + bytes > Budget) {
            ++rtLink.deferred;
            return false;
        }
        const auto at = rtLink.geometry.size();
        rtLink.geometry.resize(at + bytes, 0);
        const rt_link::GeometryRecord record{key, vertexCount, triangleCount};
        auto* write = rtLink.geometry.data() + at;
        std::memcpy(write, &record, sizeof(record));
        write += sizeof(record);
        std::memcpy(write, rtLink.positions.data(), rtLink.positions.size() * sizeof(float));
        write += rtLink.positions.size() * sizeof(float);
        std::memcpy(write, rtLink.indices.data(), rtLink.indices.size() * sizeof(std::uint32_t));
        write += rtLink.indices.size() * sizeof(std::uint32_t);
        if (alpha) {
            std::memcpy(write, rtLink.uvs.data(), rtLink.uvs.size() * sizeof(float));
            write += rtLink.uvs.size() * sizeof(float);
            const rt_link::AlphaRecord alphaRecord{alpha->width, alpha->height, instance.alphaRef};
            std::memcpy(write, &alphaRecord, sizeof(alphaRecord));
            write += sizeof(alphaRecord);
            std::memcpy(write, alpha->texels.data(), alpha->texels.size());
            ++rtLink.alphaSent;
        }
        rtLink.sent.insert(key);
        ++geometries;
        return true;
    };
    const auto place = [&](const rt_scene::Instance& instance, std::uint64_t key, bool level = false, bool own = false) {
        if (rtLink.instances.size() >= rt_link::MaxInstances) return;
        rt_link::InstanceRecord record{};
        record.geometry = key;
        if (level) record.flags = rt_link::LevelInstance;
        if (own) record.flags |= rt_link::OwnInstance;
        std::memcpy(record.objectToWorld, instance.objectToWorld, sizeof(record.objectToWorld));
        if (rtBounce || rtView == 4) {
            const auto emitting = rtLink.emissiveGeometry.find(key);
            if (emitting != rtLink.emissiveGeometry.end()) for (const auto& triangle : emitting->second) {
                rt_link::Emitter placed{};
                placed.instance = static_cast<std::uint32_t>(rtLink.instances.size());
                placed.primitive = triangle.primitive;
                placed.power = triangle.power;
                for (unsigned i = 0; i < 3; ++i) {
                    const auto& row = instance.objectToWorld[i];
                    placed.origin[i] = row[3];
                    for (unsigned j = 0; j < 3; ++j) {
                        placed.origin[i] += row[j] * triangle.origin[j];
                        placed.edgeU[i] += row[j] * triangle.edgeU[j];
                        placed.edgeV[i] += row[j] * triangle.edgeV[j];
                    }
                }
                placed.power *= EmitterArea(placed);
                if (std::isfinite(placed.power) && placed.power > 0) rtLink.emitterCandidates.push_back(placed);
            }
        }
        rtLink.instances.push_back(record);
    };

    // Characters, skinned here and rebuilt by the helper (the dynamic bit on their records) every third payload, each
    // in its own turn, placed with the pose sent last between; only within SkinnedRadius of the eye. Every pose every
    // payload, each a new bottom level in the helper, took the frame from 16 to 74 ms with a few bodies in view;
    // everything else of the last frame, the level's parts kept for good
    constexpr float SkinnedRadius = 1500.0f, NearEyeVertex = 30.0f;
    const std::uint64_t payload = ++rtLink.skinPayload;
    std::vector<std::pair<const rt_scene::Instance*, std::uint64_t>> moving;
    unsigned skinnedSent = 0;
    std::vector<std::pair<std::size_t, std::size_t>> placedBodies;
    const auto placeBody = [&](std::size_t index) {
        const auto& body = rtLink.bodies[index];
        const auto instanceIndex = rtLink.instances.size();
        place(body.instance, body.dynamicKey);
        if (rtLink.instances.size() != instanceIndex) placedBodies.emplace_back(index, instanceIndex);
    };
    for (const auto& instance : rtGather.frame.Last()) {
        if (!instance.hasWorld) {
            rtLink.skinNoWorld += instance.skinned;
            continue;
        }
        const auto key = rt_scene::GeometryKey(instance);
        if (instance.skinned) {
            if (!rtCharacters) continue;
            bool closePose = false;
            if (rtLink.lastEyeKnown) {
                double distance = 0;
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const double offset = instance.objectToWorld[axis][3] - rtLink.lastEye[axis];
                    distance += offset * offset;
                }
                closePose = rtQuality >= 2 && distance < 450.0 * 450.0;
                if (distance > double(SkinnedRadius) * SkinnedRadius) {
                    ++rtLink.skinFar;
                    continue;
                }
            }
            const auto* bones = rtGather.frame.LastBones(instance);
            if (!bones) {
                ++rtLink.skinNoBones;
                continue;
            }
            // Its body: the same piece (geometry) drawn within 64 units of where one was last, else a new one. A body
            // keeps its pose key, so the helper's pose is the right one whichever others are drawn (by their order in
            // the frame, keys moved to another character when one went out of view)
            auto& bodies = rtLink.bodies;
            std::ptrdiff_t match = -1;
            float best = 64.0f * 64.0f;
            for (std::size_t b = 0; b < bodies.size(); ++b) {
                if (bodies[b].key != key || bodies[b].lastFrame == payload) continue;
                float distance = 0;
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const float offset = bodies[b].instance.objectToWorld[axis][3] - instance.objectToWorld[axis][3];
                    distance += offset * offset;
                }
                if (distance < best) {
                    best = distance;
                    match = std::ptrdiff_t(b);
                }
            }
            if (match < 0) {
                if (bodies.size() >= 512) continue;
                RtLink::Body fresh;
                fresh.key = key;
                auto& idleKeys = rtLink.skinMeshes[key].idlePoseKeys;
                if (idleKeys.empty()) {
                    fresh.dynamicKey = (key ^ (++rtLink.bodySerial * 0x9e3779b97f4a7c15ull)) | 1;
                } else {
                    // This mesh already has a surface and UVs for the key. Its new body must send a fresh pose.
                    fresh.dynamicKey = idleKeys.back();
                    idleKeys.pop_back();
                }
                bodies.push_back(fresh);
                match = std::ptrdiff_t(bodies.size() - 1);
            }
            auto& body = bodies[std::size_t(match)];
            // Still when no bone value changed by more than 1e-4: a dead body's ragdoll comes to rest exactly, while a
            // living character's idle animation (breathing, a sitting enemy) moves them by more. A sum of all bones with
            // a tolerance relative to it hid that and could take a sitting enemy for a body
            const std::size_t boneValues = std::size_t(instance.boneRegisters) * 4;
            bool same = body.bones.size() == boneValues;
            for (std::size_t v = 0; v < boneValues && same; ++v) same = std::abs(bones[v / 4][v % 4] - body.bones[v]) <= 1e-4f;
            body.still = same ? body.still + 1 : 0;
            body.bones.resize(boneValues);
            for (std::size_t v = 0; v < boneValues; ++v) body.bones[v] = bones[v / 4][v % 4];
            body.instance = instance;
            body.lastFrame = payload;
            body.lastDepthFrame = rtLink.propFrame + 1; // the prop frame this payload counts, the depth readback's numbering
            body.missed = 0;
            const std::uint64_t dynamicKey = body.dynamicKey;
            if (body.lastPose && ((body.still >= 2 && body.posedStill) ||
                    (!closePose && payload - body.lastPose < 6 && (payload + dynamicKey) % 3 != 0))) {
                placeBody(std::size_t(match));
                ++rtLink.skinReused;
                continue;
            }
            auto& mesh = rtLink.skinMeshes[key].mesh;
            if (!mesh.valid && !mesh.indices.empty()) { // built before and failed: not again this epoch
                ++rtLink.skinExtract;
                continue;
            }
            if (!mesh.valid && !rt_scene::BuildSkinnedMesh(store, instance, mesh)) {
                mesh.indices.assign(1, 0);
                ++rtLink.skinExtract;
                continue;
            }
            if (!rt_scene::PoseSkinned(mesh, bones, instance.boneRegisters, rtLink.positions)) {
                ++rtLink.skinExtract;
                continue;
            }
            // The player's own: the arms and weapon in hand, and the body the game draws for its shadow, whose head
            // holds the camera; a vertex of theirs is within NearEyeVertex of the eye. The game casts their stencil
            // shadow itself; ours, posed every third payload, trailed it while moving (a soft second shadow with a
            // head), and in front of the flashlight, which shines from the eye, cast a shadow of its own. They go to
            // the helper as OwnInstance, which only reflection rays see (984656c and e8ac2e2 left them out, and the
            // player was gone from mirrors and floors)
            body.eyeAnchor = false;
            if (rtLink.lastEyeKnown) {
                const auto& m = instance.objectToWorld;
                for (std::size_t v = 0; v + 2 < rtLink.positions.size() && !body.eyeAnchor; v += 3) {
                    const float* q = &rtLink.positions[v];
                    double d = 0;
                    for (unsigned r = 0; r < 3; ++r) {
                        const double w = m[r][0] * q[0] + m[r][1] * q[1] + m[r][2] * q[2] + m[r][3] - rtLink.lastEye[r];
                        d += w * w;
                    }
                    body.eyeAnchor = d < double(NearEyeVertex) * NearEyeVertex;
                }
            }
            rtLink.indices = mesh.indices;
            const auto vertexCount = std::uint32_t(rtLink.positions.size() / 3);
            const auto triangleCount = std::uint32_t(rtLink.indices.size() / 3);
            const auto bytes = rt_link::RecordBytes(vertexCount, triangleCount);
            if (rtLink.geometry.size() + bytes > Budget || triangleCount >= rt_link::DynamicGeometry) {
                ++rtLink.skinBudget;
                continue;
            }
            const auto at = rtLink.geometry.size();
            rtLink.geometry.resize(at + bytes, 0);
            const rt_link::GeometryRecord record{dynamicKey, vertexCount, triangleCount | rt_link::DynamicGeometry};
            std::memcpy(rtLink.geometry.data() + at, &record, sizeof(record));
            std::memcpy(rtLink.geometry.data() + at + sizeof(record), rtLink.positions.data(), rtLink.positions.size() * sizeof(float));
            std::memcpy(rtLink.geometry.data() + at + sizeof(record) + rtLink.positions.size() * sizeof(float),
                rtLink.indices.data(), rtLink.indices.size() * sizeof(std::uint32_t));
            ++geometries;
            ++skinnedSent;
            ++rtLink.skinSent;
            body.lastPose = payload;
            body.posedStill = body.still >= 2;
            // Its texture: sent once a pose (the helper keeps it for the key across rebuilds); without it a character
            // hit off screen showed as a grey figure
            QueueRtMaterial(instance, dynamicKey, store, true);
            placeBody(std::size_t(match));
            continue;
        }
        if (rt_scene::PlacedAsIs(instance)) rtLink.level.try_emplace(key, instance);
        else moving.emplace_back(&instance, key);
    }
    rtLink.lastSkinned = skinnedSent;

    const auto origin = [](const rt_scene::Instance& instance) {
        return std::array<float, 3>{instance.objectToWorld[0][3], instance.objectToWorld[1][3], instance.objectToWorld[2][3]};
    };
    const auto distanceSquared = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        float sum = 0;
        for (unsigned i = 0; i < 3; ++i) sum += (a[i] - b[i]) * (a[i] - b[i]);
        return sum;
    };
    // The head and legs share an origin in the same frame. At a run that origin can move more than four units
    // between payloads. Keep an identified body under the camera when looking down hides its head.
    std::vector<std::array<float, 3>> ownOrigins;
    for (const auto& placed : placedBodies) {
        const auto& body = rtLink.bodies[placed.first];
        const auto at = origin(body.instance);
        const double x = at[0] - rtLink.lastEye[0], z = at[2] - rtLink.lastEye[2];
        const bool stillUnderEye = body.own && rtLink.lastEyeKnown && x * x + z * z <= 48.0 * 48.0 &&
            std::abs(at[1] - rtLink.lastEye[1]) <= 200.0;
        if (body.eyeAnchor || stillUnderEye) ownOrigins.push_back(at);
    }
    for (const auto& [bodyIndex, instanceIndex] : placedBodies) {
        auto& body = rtLink.bodies[bodyIndex];
        const auto at = origin(body.instance);
        body.own = std::any_of(ownOrigins.begin(), ownOrigins.end(), [&](const auto& ownOrigin) {
            return distanceSquared(ownOrigin, at) < 4.0f * 4.0f;
        });
        if (body.own) {
            rtLink.instances[instanceIndex].flags |= rt_link::OwnInstance;
            ++rtLink.skinNearEye;
        }
    }

    // Bodies not drawn this payload: one at rest for 90 payloads (dead) stays in its last pose, as
    // the props do, so reflections show the bodies of a fight out of view; it goes once its place is in sight but the
    // game does not draw it (taken away, gibbed). One that moved lately (a living character) goes after a few payloads
    {
        constexpr unsigned BodyRestPayloads = 90, BodyMissFrames = 10;
        const auto& depth = propDepth;
        std::erase_if(rtLink.bodies, [&](auto& body) {
            if (body.lastFrame == payload) return false;
            if (!body.own) {
                if (body.still >= BodyRestPayloads && body.lastPose) {
                    bool known = false;
                    if (!depth.ready || body.lastDepthFrame >= depth.readyFrame ||
                        !SightedInDepth({body.instance.objectToWorld[0][3], body.instance.objectToWorld[1][3],
                            body.instance.objectToWorld[2][3]}, known) || ++body.missed < BodyMissFrames) {
                        place(body.instance, body.dynamicKey);
                        ++rtLink.skinKept;
                        return false;
                    }
                } else if (payload - body.lastFrame <= 5) {
                    return false;
                }
            }
            rtLink.skinMeshes.at(body.key).idlePoseKeys.push_back(body.dynamicKey);
            return true;
        });
    }
    for (const auto& [sourceKey, instance] : rtLink.level) {
        // Exactly where the game draws it: the derived matrix carries the rounding of two inverted clip transforms
        auto exact = instance;
        std::memset(exact.objectToWorld, 0, sizeof(exact.objectToWorld));
        exact.objectToWorld[0][0] = exact.objectToWorld[1][1] = exact.objectToWorld[2][2] = 1;
        RtUseAmbientCutout(exact);
        const auto key = rt_scene::GeometryKey(exact);
        if (key != sourceKey && rtLink.level.contains(key)) continue;
        if (!have(exact, key)) continue;
        QueueRtMaterial(exact, key, store);
        place(exact, key, true);
    }
    // This frame's rigid objects into the kept props: in the very place (same geometry, within a unit), else following
    // one of the same geometry drawn within the last PropFollowFrames frames within 128 units, else new. Only drawn
    // the frame before and within 64 units, a swinging lamp's shade at 17 fps left copies at old phases, which shadowed
    // the lamp's own light (a wall in shade after the lamp came to rest)
    constexpr std::uint64_t PropFollowFrames = 5, PropSettleFrames = 60;
    auto& props = rtLink.props;
    const auto frame = ++rtLink.propFrame;
    std::vector<std::ptrdiff_t> propOf(moving.size(), -1);
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (std::size_t m = 0; m < moving.size(); ++m) {
            if (propOf[m] >= 0) continue;
            const auto& [instance, key] = moving[m];
            const auto at = origin(*instance);
            float best = pass == 0 ? 1.0f : 128.0f * 128.0f;
            for (std::size_t p = 0; p < props.size(); ++p) {
                if (props[p].key != key || props[p].lastFrame == frame ||
                    (pass == 1 && props[p].lastFrame + PropFollowFrames < frame)) continue;
                const float distance = distanceSquared(origin(props[p].instance), at);
                if (distance <= best) {
                    best = distance;
                    propOf[m] = std::ptrdiff_t(p);
                }
            }
            if (propOf[m] >= 0) props[std::size_t(propOf[m])].lastFrame = frame;
        }
    }
    const std::array<float, 3> lastEye{float(rtLink.lastEye[0]), float(rtLink.lastEye[1]), float(rtLink.lastEye[2])};
    for (std::size_t m = 0; m < moving.size(); ++m) {
        const auto& [instance, key] = moving[m];
        const bool nearEye = rtLink.lastEyeKnown && distanceSquared(origin(*instance), lastEye) < 80.0f * 80.0f;
        if (propOf[m] < 0) {
            if (props.size() >= 4096) continue;
            props.push_back({*instance, key, frame, 0, 0, nearEye});
            continue;
        }
        auto& prop = props[std::size_t(propOf[m])];
        if (distanceSquared(origin(prop.instance), origin(*instance)) > 1.0f) prop.movedFrame = frame;
        prop.instance = *instance;
        prop.missed = 0;
        prop.nearEye = nearEye;
    }
    // A kept prop the game did not draw in the frame the read back depth comes from, whose place was well in view
    // then (within 15 m, inside the middle of the frame) and in sight (the depth there not nearer by more than a
    // prop's size): counted, and dropped after PropMissFrames such frames. Hidden behind a wall it stays
    constexpr unsigned PropMissFrames = 10;
    const auto& depth = propDepth;
    const auto sighted = [&](const std::array<float, 3>& at) {
        bool known = false;
        if (SightedInDepth(at, known)) return true;
        if (known) ++rtLink.propsHidden;
        return false;
    };
    std::erase_if(props, [&](auto& prop) {
        if (prop.lastFrame == frame) return false;
        if (prop.nearEye) return true;
        // One that moved lately and is no longer drawn: where it is now is unknown (still swinging, falling), and a
        // copy left behind would shadow and reflect where nothing is. It returns when drawn again
        if (prop.movedFrame && frame - prop.movedFrame < PropSettleFrames && frame - prop.lastFrame > PropFollowFrames) {
            ++rtLink.propsRemoved;
            return true;
        }
        if (!depth.ready || prop.lastFrame >= depth.readyFrame || !sighted(origin(prop.instance))) return false;
        if (++prop.missed >= PropMissFrames) {
            ++rtLink.propsRemoved;
            return true;
        }
        return false;
    });
    for (const auto& prop : props) {
        auto instance = prop.instance;
        RtUseAmbientCutout(instance);
        const auto key = rt_scene::GeometryKey(instance);
        if (!have(instance, key)) continue;
        QueueRtMaterial(instance, key, store);
        place(instance, key, false, prop.nearEye);
    }

    std::memcpy(rtLink.view + rt_link::GeometryOffset, rtLink.geometry.data(), rtLink.geometry.size());
    std::memcpy(rtLink.view + rt_link::InstancesOffset, rtLink.instances.data(), rtLink.instances.size() * sizeof(rt_link::InstanceRecord));
    header.epoch = rtLink.epoch;
    header.geometryCount = geometries;
    header.geometryBytes = std::uint32_t(rtLink.geometry.size());
    header.instanceCount = std::uint32_t(rtLink.instances.size());
    header.emitterCount = 0;
    header.particleCount = 0;
    auto& candidates = rtLink.lightCandidates;
    candidates.clear();
    double eye[3]{};
    bool haveEye = false;
    try {
        const auto inverse = fsr_live::Inverse(fsr_live::RecoverCamera(live.camera).viewProjection);
        for (unsigned i = 0; i < 3; ++i) eye[i] = inverse[i][2] / inverse[3][2];
        haveEye = std::isfinite(eye[0]) && std::isfinite(eye[1]) && std::isfinite(eye[2]);
    } catch (const std::runtime_error&) {
    }
    if (haveEye) {
        std::copy_n(eye, 3, rtLink.lastEye);
        rtLink.lastEyeKnown = true;
    }
    const std::size_t drawnLights = UpdateLevelLights(candidates, haveEye ? eye : nullptr);
    header.lightCount = static_cast<std::uint32_t>(std::min<std::size_t>(candidates.size(), rt_link::MaxLights));
    header.shadowLightCount = rtLampShadows
        ? static_cast<std::uint32_t>(std::min<std::size_t>(drawnLights, rt_link::ShadowLights)) : 0;
    if (!haveEye) {
        header.lightCount = 0;
        header.shadowLightCount = 0;
    } else if (header.lightCount || !rtLink.emitterCandidates.empty()) try {
        auto& emitters = rtLink.emitterCandidates;
        header.emitterCount = static_cast<std::uint32_t>(std::min<std::size_t>(emitters.size(), rt_link::MaxEmitters));
        const auto emitterPriority = [&](const rt_link::Emitter& emitter) {
            double distanceSquared = 0;
            for (unsigned i = 0; i < 3; ++i) {
                const double offset = emitter.origin[i] + (emitter.edgeU[i] + emitter.edgeV[i]) / 3 - eye[i];
                distanceSquared += offset * offset;
            }
            return emitter.power / (160000.0 + distanceSquared);
        };
        std::partial_sort(emitters.begin(), emitters.begin() + header.emitterCount, emitters.end(),
            [&](const auto& a, const auto& b) { return emitterPriority(a) > emitterPriority(b); });
        std::copy_n(emitters.begin(), header.emitterCount, header.emitters);
        if (!rtFrameParticles.empty()) {
            header.particleCount = static_cast<std::uint32_t>(std::min<std::size_t>(rtFrameParticles.size(), rt_link::MaxParticles));
            const auto particlePriority = [&](const rt_link::Particle& p) {
                double d2 = 0;
                for (unsigned i = 0; i < 3; ++i) {
                    const double o = p.position[i] - eye[i];
                    d2 += o * o;
                }
                return double(p.radius) * std::abs(double(p.alpha)) / (2500.0 + d2);
            };
            std::partial_sort(rtFrameParticles.begin(), rtFrameParticles.begin() + header.particleCount, rtFrameParticles.end(),
                [&](const auto& a, const auto& b) { return particlePriority(a) > particlePriority(b); });
            std::copy_n(rtFrameParticles.begin(), header.particleCount, header.particles);
        }
        const auto priority = [&](const rt_link::Light& light) {
            double distance = 0;
            for (unsigned i = 0; i < 3; ++i) {
                const double offset = (light.position[i] - eye[i]) * light.inverseRadius;
                distance += offset * offset;
            }
            return std::max({0.01f, light.color[0], light.color[1], light.color[2]}) / (1 + distance);
        };
        const auto first = candidates.begin(), last = candidates.end();
        const auto visible = first + drawnLights;
        const auto shadowEnd = first + header.shadowLightCount;
        if (shadowEnd != first)
            std::partial_sort(first, shadowEnd, visible, [&](const auto& a, const auto& b) { return priority(a) > priority(b); });
        std::partial_sort(shadowEnd, first + header.lightCount, last, [&](const auto& a, const auto& b) {
            const bool usableA = a.type == rt_link::Point || a.texture, usableB = b.type == rt_link::Point || b.texture;
            if (usableA != usableB) return usableA;
            return priority(a) > priority(b);
        });
        std::copy_n(first, header.lightCount, header.lights);
        rtLink.lightsSent = header.lightCount;
        rtLink.lightsDrawnSent = 0;
        for (unsigned i = 0; i < header.lightCount; ++i) {
            auto& light = header.lights[i];
            if (light.texture && !QueueRtTexture(light.texture)) light.texture = 0;
            if (light.flags & rt_link::LightDrawn) ++rtLink.lightsDrawnSent;
        }
    } catch (const std::runtime_error&) {
        header.lightCount = 0;
        header.shadowLightCount = 0;
        header.emitterCount = 0;
    }
    if (!rtLink.texturePayload.empty())
        std::memcpy(rtLink.view + rt_link::TexturesOffset, rtLink.texturePayload.data(), rtLink.texturePayload.size());
    if (!rtLink.materialPayload.empty())
        std::memcpy(rtLink.view + rt_link::MaterialsOffset, rtLink.materialPayload.data(), rtLink.materialPayload.size());
    header.textureBytes = static_cast<std::uint32_t>(rtLink.texturePayload.size());
    header.materialBytes = static_cast<std::uint32_t>(rtLink.materialPayload.size());
    MemoryBarrier();
    header.serial = ++rtLink.serial;
    ++rtLink.payloads;
    rtLink.lastGeometries = geometries;
    rtLink.lastInstances = unsigned(rtLink.instances.size());
    rtLink.lastBytes = rtLink.geometry.size();
}

// GPU copies shared with the helper. Diffuse lighting is consumed in the scene that supplied its depth.
struct RtCopy {
    const char* name;
    IDirect3DTexture9* texture = nullptr;
    IDirect3DDevice9* device = nullptr;
    UINT width = 0, height = 0;
    unsigned copies = 0;     // frames copied in a row; 0 while none is fit to read
    bool failed = false;
    D3DFORMAT format = D3DFMT_UNKNOWN;
};
RtCopy rtOcclusion{"occlusion"}, rtBounceCopy{"bounce"}, rtReflectionCopy{"reflection"}, rtShadowCopy{"lamp-shadows"},
    rtNativeColor{"native-color"}, rtAmbientOnly{"ambient-only"};

void ReleaseRtCopy(RtCopy& copy)
{
    if (copy.texture) IDirect3DTexture9_Release(copy.texture);
    copy.texture = nullptr;
    copy.copies = 0;
}

void ReleaseRtOutputs()
{
    for (auto* copy : {&rtOcclusion, &rtBounceCopy, &rtReflectionCopy, &rtShadowCopy, &rtNativeColor, &rtAmbientOnly}) {
        ReleaseRtCopy(*copy);
        copy->failed = false;
    }
    rtShadowLightCount = 0;
}

// The texture this frame's copy goes into, or nullptr: not wanted, the helper without a scene yet, or no texture
IDirect3DTexture9* RtCopyForFrame(RtCopy& copy, IDirect3DDevice9* device, bool wanted, UINT width, UINT height,
    D3DFORMAT format = D3DFMT_A16B16G16R16F)
{
    bool ready = wanted && rtLink.view && !copy.failed;
    if (ready) {
        const auto& header = *reinterpret_cast<const rt_link::Header*>(rtLink.view);
        ready = header.state == rt_link::State::Ready && header.instancesBuilt > 0 && !rtLink.instances.empty();
    }
    if (!ready) {
        copy.copies = 0;
        return nullptr;
    }
    if (copy.device != device || copy.width != width || copy.height != height || copy.format != format) ReleaseRtCopy(copy);
    if (!copy.texture) {
        const HRESULT created = IDirect3DDevice9_CreateTexture(device, width, height, 1, D3DUSAGE_RENDERTARGET,
            format, D3DPOOL_DEFAULT, &copy.texture, nullptr);
        if (FAILED(created)) {
            Log("error stage=rt-copy-texture name=%s hresult=0x%08X", copy.name, unsigned(created));
            copy.texture = nullptr;
            copy.failed = true;
            return nullptr;
        }
        copy.device = device;
        copy.width = width;
        copy.height = height;
        copy.format = format;
        Log("status stage=rt-copy name=%s size=%ux%u", copy.name, width, height);
    }
    return copy.texture;
}

// The scene as the ambient pass left it, before the first lamp adds its light. FEAR draws like Doom 3: the depth, the
// ambient pass over every opaque surface (each object's own ambient colour, its emissive light), then each lamp added
// with stencil shadows. The game's ambient is its stand-in for bounced light, and the traced bounce added on top of it
// counted that light twice: a dim corridor's shadows came out twice as bright as the game's. The composite
// (indirect_light.hlsl) adds the bounce only beyond this copy. Should a lamp's light already be in it, the bounce is
// only smaller there, never darker than the game.
void CaptureAmbientOnly(IDirect3DDevice9* device)
{
    if (rtAmbientOnlyCopied || (!rtBounce && rtView != 4) || !gbufferTargets.written || live.evaluated ||
        !LiveActive() || !live.backBuffer) return;
    // At a lamp's light pass, never at Sikkmod's PointFill: that pass (SRCALPHA/ONE, 0x629429E4D11809E2, seen on a
    // vending machine's panel) comes right after its own surface's ambient pass, before the rest of the ambient pass,
    // and took the copy with most of the level still unlit (62fa703; a567029 had brought it back)
    {
        IDirect3DPixelShader9* pixel = nullptr;
        if (FAILED(IDirect3DDevice9_GetPixelShader(device, &pixel)) || !pixel || LookupShader(pixel).inverseLightRadius < 0) return;
    }
    DWORD blend = FALSE, destination = 0, operation = 0;
    if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend)) || !blend ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_DESTBLEND, &destination)) || destination != D3DBLEND_ONE ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_BLENDOP, &operation)) || operation != D3DBLENDOP_ADD) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool scene = target == live.backBuffer;
    D3DSURFACE_DESC desc{};
    const bool described = SUCCEEDED(IDirect3DSurface9_GetDesc(target, &desc));
    if (!scene || !described || desc.Width != live.width || desc.Height != live.height) {
        IDirect3DSurface9_Release(target);
        return;
    }
    rtAmbientOnlyCopied = true; // one try a frame, done or not
    auto* texture = RtCopyForFrame(rtAmbientOnly, device, true, desc.Width, desc.Height, desc.Format);
    HRESULT result = texture ? S_OK : E_FAIL;
    IDirect3DSurface9* surface = nullptr;
    if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(texture, 0, &surface);
    if (SUCCEEDED(result)) result = original.StretchRect(device, target, nullptr, surface, nullptr, D3DTEXF_NONE);
    if (surface) IDirect3DSurface9_Release(surface);
    IDirect3DSurface9_Release(target);
    if (FAILED(result)) {
        rtAmbientOnlyCopied = false;
        rtAmbientOnly.copies = 0;
        static unsigned reported = 0;
        if (texture && reported++ < 3) Log("error stage=rt-ambient-only-copy hresult=0x%08X", unsigned(result));
        return;
    }
    rtAmbientOnly.copies = 1;
    ++rtAmbientOnlyCopies;
    static bool reported = false;
    if (!reported) {
        IDirect3DPixelShader9* pixel = nullptr;
        DWORD source = 0;
        IDirect3DDevice9_GetRenderState(device, D3DRS_SRCBLEND, &source);
        std::uint64_t hash = 0;
        if (SUCCEEDED(IDirect3DDevice9_GetPixelShader(device, &pixel)) && pixel) hash = LookupShader(pixel).hash;
        Log("status stage=rt-ambient-only first_additive_ps=0x%016llX src_blend=%lu", static_cast<unsigned long long>(hash),
            static_cast<unsigned long>(source));
        reported = true;
    }
}

// Keep the rays' input free of their own earlier results, and of effects such as bloom.
IDirect3DTexture9* CopyNativeColor(IDirect3DDevice9* device, IDirect3DSurface9* source)
{
    D3DSURFACE_DESC desc{};
    if (!source || FAILED(IDirect3DSurface9_GetDesc(source, &desc)) ||
        (desc.Format != D3DFMT_A8R8G8B8 && desc.Format != D3DFMT_X8R8G8B8) ||
        desc.Width != live.width || desc.Height != live.height) return nullptr;
    auto* texture = RtCopyForFrame(rtNativeColor, device, true, desc.Width, desc.Height, desc.Format);
    if (!texture) return nullptr;
    IDirect3DSurface9* surface = nullptr;
    HRESULT result = IDirect3DTexture9_GetSurfaceLevel(texture, 0, &surface);
    if (SUCCEEDED(result)) {
        result = original.StretchRect(device, source, nullptr, surface, nullptr, D3DTEXF_NONE);
        IDirect3DSurface9_Release(surface);
    }
    if (SUCCEEDED(result)) return texture;
    Log("error stage=rt-native-color-copy hresult=0x%08X", unsigned(result));
    rtNativeColor.failed = true;
    return nullptr;
}

[[maybe_unused]] IDirect3DTexture9* RtOcclusionForFrame(IDirect3DDevice9* device)
{
    return RtCopyForFrame(rtOcclusion, device, rtAmbientOcclusion && rtView != 3, (live.width + 1) / 2, (live.height + 1) / 2);
}

[[maybe_unused]] IDirect3DTexture9* RtBounceForFrame(IDirect3DDevice9* device)
{
    return RtCopyForFrame(rtBounceCopy, device, rtBounce && rtView != 3, (live.width + 1) / 2, (live.height + 1) / 2);
}

[[maybe_unused]] IDirect3DTexture9* RtReflectionForFrame(IDirect3DDevice9* device)
{
    // At the render size: the helper traces the reflections there (rt_server.hpp Trace)
    return RtCopyForFrame(rtReflectionCopy, device, rtReflections && rtView != 3 && gbufferTargets.specularWritten,
        live.width, live.height);
}

[[maybe_unused]] IDirect3DTexture9* RtShadowsForFrame(IDirect3DDevice9* device)
{
    const bool ready = rtLink.view && reinterpret_cast<const rt_link::Header*>(rtLink.view)->shadowLightCount > 0;
    return RtCopyForFrame(rtShadowCopy, device, rtLampShadows && ready, rt_link::ShadowWidth, rt_link::ShadowHeight);
}

void RtCopied(bool reflection, bool shadows)
{
    rtReflectionCopy.copies = reflection ? rtReflectionCopy.copies + 1 : 0;
    if (reflection) {
        try {
            rtLightingPreviousCamera = fsr_live::RecoverCamera(live.camera).viewProjection;
            rtLightingPreviousJitter = {live.jitterPixels[0], live.jitterPixels[1]};
        } catch (const std::runtime_error&) {
            rtReflectionCopy.copies = 0;
        }
    }
    rtShadowCopy.copies = shadows ? rtShadowCopy.copies + 1 : 0;
    rtShadowLightCount = 0;
    if (shadows) {
        const auto& header = *reinterpret_cast<const rt_link::Header*>(rtLink.view);
        rtShadowLightCount = std::min(header.shadowLightCount, rt_link::ShadowLights);
        std::copy_n(header.lights, rtShadowLightCount, rtShadowLights.begin());
    }
}

// The last frame's copy of a ray-traced result at this size, once one has landed
IDirect3DTexture9* RtCopyToApply(const RtCopy& copy, bool wanted, UINT width, UINT height)
{
    // The copy of a frame is queued behind the helper's work: two frames in, the first has surely landed
    if (!wanted || copy.copies < 2 || copy.width != width || copy.height != height) return nullptr;
    return copy.texture;
}

// This frame's ambient-only scene (CaptureAmbientOnly), once taken
IDirect3DTexture9* RtAmbientOnlyToApply(UINT width, UINT height)
{
    if (!rtAmbientOnlyCopied || !rtAmbientOnly.copies || rtAmbientOnly.width != width || rtAmbientOnly.height != height)
        return nullptr;
    return rtAmbientOnly.texture;
}

IDirect3DTexture9* RtReflectionToApply(UINT width, UINT height)
{
    return RtCopyToApply(rtReflectionCopy, LiveActive() && rtReflections, width, height);
}

IDirect3DTexture9* RtShadowsToApply()
{
    return RtCopyToApply(rtShadowCopy, LiveActive() && rtLampShadows, rt_link::ShadowWidth, rt_link::ShadowHeight);
}

// A draw without indices, only for the sampled frame
void RtSceneSampleDraw(IDirect3DDevice9* device, UINT count)
{
    if (!rtGather.sampling || !count || !LiveBackBuffer(device)) return;
    const shader_bytecode::Metadata* metadata = nullptr;
    int scaleRegister = -1;
    SampleDraw(device, count, DepthPassDraw(device, metadata, scaleRegister));
}

const shader_bytecode::Metadata* RtAmbientMaterial(IDirect3DDevice9* device)
{
    if (live.evaluated || !LiveActive() ||
        (!rtAmbientOcclusion && !rtBounce && !rtReflections && !rtLampShadows && !rtLampLight && !rtView))
        return nullptr;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return nullptr;
    const auto& metadata = LookupShader(shader);
    if ((metadata.diffuseSampler < 0 && metadata.emissiveSampler < 0) || !metadata.hash || metadata.depthEncodeRG ||
        metadata.inverseLightRadius >= 0 || metadata.fillLight ||
        detail_texture::Glass(metadata.hash) || shader_bytecode::IsSkyMaterial(metadata)) return nullptr;
    DWORD blend = TRUE;
    if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend)) || blend) return nullptr;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return nullptr;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    return mainScene ? &metadata : nullptr;
}

// An additive layer can supply an authored emissive map to the surface underneath it. Sikkmod's PointFill pass
// also uses SRCALPHA/ONE, with the surface's diffuse map and vObjectFillLightColor.
const shader_bytecode::Metadata* RtGlowLayer(IDirect3DDevice9* device)
{
    if (live.evaluated || !LiveActive() || (!rtBounce && !rtReflections && rtView != 4 && rtView != 5)) return nullptr;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return nullptr;
    const auto& metadata = LookupShader(shader);
    if (metadata.emissiveSampler < 0 || !metadata.hash || metadata.depthEncodeRG ||
        metadata.inverseLightRadius >= 0 || metadata.fillLight || detail_texture::Glass(metadata.hash) ||
        shader_bytecode::IsSkyMaterial(metadata)) return nullptr;
    DWORD blend = FALSE, source = 0, destination = 0, operation = 0;
    if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend)) || !blend ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_SRCBLEND, &source)) ||
        (source != D3DBLEND_SRCALPHA && source != D3DBLEND_ONE) ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_DESTBLEND, &destination)) || destination != D3DBLEND_ONE ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_BLENDOP, &operation)) || operation != D3DBLENDOP_ADD) return nullptr;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return nullptr;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    return mainScene ? &metadata : nullptr;
}

std::uint32_t ReadRtAmbientColor(IDirect3DDevice9* device)
{
    IDirect3DVertexShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &shader)) || !shader) return 0;
    const int slot = LookupShader(shader).lightColor;
    float rgb[4]{};
    if (slot < 0 || FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, slot, rgb, 1))) return 0;
    // Sikkmod's ambient pass clamps vObjectLightColor to this minimum before converting it to linear light.
    constexpr float minimum[] = {0.12f, 0.13f, 0.14f};
    std::uint32_t encoded = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (!std::isfinite(rgb[i])) return 0;
        encoded |= static_cast<std::uint32_t>(std::lround(255.0f * std::clamp(rgb[i], minimum[i], 1.0f))) << (8 * i);
    }
    return encoded;
}

void GatherRtParticles(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base, UINT startVertexOrIndex,
    UINT primCount, bool indexed, const void* upVertices, UINT upStride)
{
    if (!rtEnabled || !rtReflections || !LiveActive() || live.evaluated || !live.cameraSeen ||
        type != D3DPT_TRIANGLELIST || primCount < 2 || rtFrameParticles.size() >= 256) return;
    DWORD blend = 0, zEnable = 0, zWrite = 1, src = 0, dst = 0;
    if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend)) || !blend ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ZENABLE, &zEnable)) || !zEnable ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ZWRITEENABLE, &zWrite)) || zWrite ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_SRCBLEND, &src)) || src != D3DBLEND_SRCALPHA ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_DESTBLEND, &dst)) ||
        (dst != D3DBLEND_INVSRCALPHA && dst != D3DBLEND_ONE)) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    if (!mainScene) return;

    // Skip glass/light passes (they have inverseLightRadius or normalSampler).
    IDirect3DPixelShader9* ps = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetPixelShader(device, &ps)) && ps) {
        UseShaderTable(device);
        const auto& pm = LookupShader(ps);
        if (pm.inverseLightRadius >= 0 || pm.normalSampler >= 0 || pm.nativeGBuffer) return;
    }

    // Locate POSITION (float3) and optional COLOR0 (D3DCOLOR) in the active vertex format.
    int posOffset = -1, colOffset = -1;
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetVertexDeclaration(device, &decl)) && decl) {
        UINT elemCount = 0;
        if (SUCCEEDED(IDirect3DVertexDeclaration9_GetDeclaration(decl, nullptr, &elemCount)) && elemCount > 0 && elemCount <= 32) {
            D3DVERTEXELEMENT9 elems[32]{};
            if (SUCCEEDED(IDirect3DVertexDeclaration9_GetDeclaration(decl, elems, &elemCount))) {
                for (UINT i = 0; i < elemCount && elems[i].Stream != 0xff; ++i) {
                    if (elems[i].Stream != 0) continue;
                    if (elems[i].Usage == D3DDECLUSAGE_POSITIONT) { IDirect3DVertexDeclaration9_Release(decl); return; }
                    if (elems[i].Usage == D3DDECLUSAGE_POSITION && elems[i].UsageIndex == 0 &&
                        (elems[i].Type == D3DDECLTYPE_FLOAT3 || elems[i].Type == D3DDECLTYPE_FLOAT4))
                        posOffset = elems[i].Offset;
                    if (elems[i].Usage == D3DDECLUSAGE_COLOR && elems[i].UsageIndex == 0 && elems[i].Type == D3DDECLTYPE_D3DCOLOR)
                        colOffset = elems[i].Offset;
                }
            }
        }
        IDirect3DVertexDeclaration9_Release(decl);
    } else {
        DWORD fvf = 0;
        if (SUCCEEDED(IDirect3DDevice9_GetFVF(device, &fvf)) && fvf) {
            if ((fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW) return;
            if ((fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZ) {
                posOffset = 0;
                int off = 12;
                if (fvf & D3DFVF_NORMAL) off += 12;
                if (fvf & D3DFVF_PSIZE) off += 4;
                if (fvf & D3DFVF_DIFFUSE) colOffset = off;
            }
        }
    }
    // Particle systems (smoke, dust, sparks, muzzle flashes) always carry per-vertex COLOR0 for alpha fade.
    // Requiring colOffset >= 0 skips volumetric light slices, decals, and non-particle translucent meshes.
    if (posOffset < 0 || colOffset < 0) return;

    // Recover objectToWorld transform (identity if vertices are already in world space).
    double o2w[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    IDirect3DVertexShader9* vs = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetVertexShader(device, &vs)) && vs) {
        UseShaderTable(device);
        const auto& vm = LookupShader(vs);
        float m[4][4]{};
        if (vm.objectToWorld >= 0 && SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, vm.objectToWorld, &m[0][0], 4))) {
            for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) o2w[r][c] = m[r][c];
        } else if (vm.objectToClip >= 0 && SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, vm.objectToClip, &m[0][0], 4))) {
            try {
                const auto invVp = fsr_live::Inverse(fsr_live::RecoverCamera(live.camera).viewProjection);
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 4; ++c) {
                        double s = 0;
                        for (int k = 0; k < 4; ++k) s += invVp[r][k] * m[k][c];
                        o2w[r][c] = s;
                    }
            } catch (const std::runtime_error&) {
                return;
            }
        }
    } else {
        D3DMATRIX wm{};
        if (SUCCEEDED(IDirect3DDevice9_GetTransform(device, D3DTS_WORLD, &wm))) {
            // D3D fixed-function matrices are transposed relative to row-major HLSL mul(M, v)
            for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) o2w[r][c] = wm.m[c][r];
        }
    }

    // Camera forward vector in world space (row 3 of viewProjection is view-space Z axis).
    float camFwd[3] = {0, 0, 1};
    bool hasCamFwd = false;
    try {
        const auto vp = fsr_live::RecoverCamera(live.camera).viewProjection;
        const double fl = std::sqrt(vp[3][0] * vp[3][0] + vp[3][1] * vp[3][1] + vp[3][2] * vp[3][2]);
        if (fl > 1e-6) {
            camFwd[0] = float(vp[3][0] / fl);
            camFwd[1] = float(vp[3][1] / fl);
            camFwd[2] = float(vp[3][2] / fl);
            hasCamFwd = true;
        }
    } catch (const std::runtime_error&) {}
    if (!hasCamFwd) return;

    const bool additive = (dst == D3DBLEND_ONE);
    auto processVertices = [&](const std::uint8_t* bytes, std::size_t byteSize, UINT stride, UINT streamOffset) {
        if (!bytes || stride < UINT(posOffset + 12) || (colOffset >= 0 && stride < UINT(colOffset + 4))) return;
        const UINT quads = std::min<UINT>(primCount / 2, 64);
        const UINT firstVertex = indexed ? UINT(std::max<INT>(0, base)) : startVertexOrIndex;
        for (UINT q = 0; q < quads; ++q) {
            const UINT v0 = firstVertex + q * 4;
            const std::size_t need = std::size_t(streamOffset) + std::size_t(v0 + 4) * stride;
            if (need > byteSize) break;
            float wpos[4][3]{};
            for (UINT k = 0; k < 4; ++k) {
                float p[3]{};
                std::memcpy(p, bytes + streamOffset + std::size_t(v0 + k) * stride + posOffset, 12);
                for (int r = 0; r < 3; ++r)
                    wpos[k][r] = float(o2w[r][0] * p[0] + o2w[r][1] * p[1] + o2w[r][2] * p[2] + o2w[r][3]);
            }
            float center[3] = {
                0.25f * (wpos[0][0] + wpos[1][0] + wpos[2][0] + wpos[3][0]),
                0.25f * (wpos[0][1] + wpos[1][1] + wpos[2][1] + wpos[3][1]),
                0.25f * (wpos[0][2] + wpos[1][2] + wpos[2][2] + wpos[3][2]),
            };
            float r2Max = 0, r2Min = 1e30f;
            for (UINT k = 0; k < 4; ++k) {
                const float dx = wpos[k][0] - center[0], dy = wpos[k][1] - center[1], dz = wpos[k][2] - center[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                r2Max = std::max(r2Max, d2);
                r2Min = std::min(r2Min, d2);
            }
            // Reject irregular triangles/glass shards: billboard sprites have 4 equidistant corners.
            if (r2Max <= 0 || r2Min < 0.65f * r2Max) continue;
            // Reject world-aligned floor shards / wall decals: billboard particles face the camera.
            const float e1[3] = {wpos[1][0] - wpos[0][0], wpos[1][1] - wpos[0][1], wpos[1][2] - wpos[0][2]};
            const float e2[3] = {wpos[2][0] - wpos[0][0], wpos[2][1] - wpos[0][1], wpos[2][2] - wpos[0][2]};
            const float qn[3] = {
                e1[1] * e2[2] - e1[2] * e2[1],
                e1[2] * e2[0] - e1[0] * e2[2],
                e1[0] * e2[1] - e1[1] * e2[0],
            };
            const float qnLen = std::sqrt(qn[0] * qn[0] + qn[1] * qn[1] + qn[2] * qn[2]);
            if (qnLen < 1e-4f) continue;
            const float facing = std::abs(qn[0] * camFwd[0] + qn[1] * camFwd[1] + qn[2] * camFwd[2]) / qnLen;
            if (facing < 0.80f) continue;
            const float radius = std::sqrt(r2Max) * 0.65f;
            if (!std::isfinite(radius) || radius < 3.0f || radius > 90.0f) continue;

            float col[3] = {0.55f, 0.55f, 0.55f};
            float alpha = 0.35f;
            {
                DWORD argb = 0xffffffffu;
                std::memcpy(&argb, bytes + streamOffset + std::size_t(v0) * stride + colOffset, 4);
                const float b = float(argb & 0xffu) / 255.0f;
                const float g = float((argb >> 8) & 0xffu) / 255.0f;
                const float r = float((argb >> 16) & 0xffu) / 255.0f;
                const float a = float((argb >> 24) & 0xffu) / 255.0f;
                col[0] = r * r;
                col[1] = g * g;
                col[2] = b * b;
                alpha = a;
            }
            if (alpha < 0.04f) continue;
            const float signedAlpha = additive ? -std::min(alpha, 0.85f) : std::min(alpha * 0.45f, 0.50f);
            // Merge nearby overlapping sprites of the same blend mode into one cloud sphere.
            bool merged = false;
            for (auto& existing : rtFrameParticles) {
                if ((existing.alpha < 0) != additive) continue;
                const float dx = existing.position[0] - center[0];
                const float dy = existing.position[1] - center[1];
                const float dz = existing.position[2] - center[2];
                const float mergeDist = 0.65f * (existing.radius + radius);
                if (dx * dx + dy * dy + dz * dz <= mergeDist * mergeDist) {
                    const float wNew = std::abs(signedAlpha), wOld = std::abs(existing.alpha);
                    const float invW = 1.0f / std::max(wOld + wNew, 1e-4f);
                    for (int c = 0; c < 3; ++c) {
                        existing.position[c] = (existing.position[c] * wOld + center[c] * wNew) * invW;
                        existing.color[c] = (existing.color[c] * wOld + col[c] * wNew) * invW;
                    }
                    existing.radius = std::min(std::max(existing.radius, radius) * 1.04f, 110.0f);
                    if (additive) existing.alpha = -std::min(-existing.alpha + wNew * 0.35f, 1.0f);
                    else existing.alpha = std::min(existing.alpha + (1.0f - existing.alpha) * signedAlpha * 0.45f, 0.55f);
                    merged = true;
                    break;
                }
            }
            if (!merged && rtFrameParticles.size() < 256) {
                rt_link::Particle p{};
                std::memcpy(p.position, center, 12);
                p.radius = radius;
                std::memcpy(p.color, col, 12);
                p.alpha = signedAlpha;
                rtFrameParticles.push_back(p);
            }
        }
    };

    if (upVertices) {
        processVertices(static_cast<const std::uint8_t*>(upVertices), std::size_t(primCount) * 3 * upStride, upStride, 0);
        return;
    }
    IDirect3DVertexBuffer9* vb = nullptr;
    UINT offsetBytes = 0, stride = 0;
    if (FAILED(IDirect3DDevice9_GetStreamSource(device, 0, &vb, &offsetBytes, &stride)) || !vb) return;
    buffer_census::WithDynamicVertexCopy(vb, [&](const std::uint8_t* data, std::size_t size) {
        processVertices(data, size, stride, offsetBytes);
    });
    IDirect3DVertexBuffer9_Release(vb);
}

void RtSceneDraw(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT vertices, UINT start,
    UINT count)
{
    if (!buffer_census::copyBuffers || !count || !LiveBackBuffer(device)) return;
    // Skip compressed-depth viewmodel/overlay passes (first-person weapon) before they enter the RT scene
    D3DVIEWPORT9 vp{};
    if (SUCCEEDED(IDirect3DDevice9_GetViewport(device, &vp)) && (vp.MinZ > 0.01f || vp.MaxZ < 0.99f))
        return;
    const shader_bytecode::Metadata* metadata = nullptr;
    int scaleRegister = -1, depthDiffuseSlot = -1;
    const bool depthPass = DepthPassDraw(device, metadata, scaleRegister, &depthDiffuseSlot);
    if (rtGather.sampling) SampleDraw(device, count, depthPass);
    if (depthPass) ++rtGather.depthDraws;
    if (type != D3DPT_TRIANGLELIST) {
        if (depthPass) ++rtGather.notTriangleList;
        return;
    }
    const auto* materialShader = depthPass ? nullptr : RtAmbientMaterial(device);
    const auto* glowShader = depthPass || materialShader ? nullptr : RtGlowLayer(device);
    if (!depthPass && !materialShader && !glowShader) return;

    rt_scene::Instance instance;
    IDirect3DVertexBuffer9* buffer = nullptr;
    IDirect3DIndexBuffer9* indices = nullptr;
    UINT offset = 0, stride = 0;
    IDirect3DDevice9_GetStreamSource(device, 0, &buffer, &offset, &stride);
    IDirect3DDevice9_GetIndices(device, &indices);
    instance.vertexBuffer = buffer;
    instance.indexBuffer = indices;
    if (buffer) IDirect3DVertexBuffer9_Release(buffer);
    if (indices) IDirect3DIndexBuffer9_Release(indices);
    if (!buffer || !indices) {
        if (depthPass) ++rtGather.noBuffers;
        return;
    }
    instance.streamOffset = offset;
    instance.stride = stride;
    instance.baseVertex = base;
    instance.minIndex = minIndex;
    instance.vertexCount = vertices;
    instance.startIndex = start;
    instance.triangleCount = count;
    if (glowShader) {
        const auto group = rtLink.materials.find(rt_scene::MaterialRangeKey(instance));
        if (group == rtLink.materials.end()) return;
        auto& ranges = group->second;
        const auto found = std::find_if(ranges.begin(), ranges.end(), [&](const auto& range) {
            return range.start == start && range.triangles == count;
        });
        if (found == ranges.end() || !found->material.diffuse) return;

        const std::uint32_t glow = ReadRtTexture(device, glowShader->emissiveSampler);
        const auto texture = glow ? rtLink.textures.find(glow) : rtLink.textures.end();
        if (texture == rtLink.textures.end() || !texture->second.emits) return;
        if (found->material.emissive == glow) return;
        static unsigned logged = 0;
        if (logged < 16) {
            Log("status stage=rt-glow-layer shader=0x%016llX texture=%u diffuse=%u", static_cast<unsigned long long>(glowShader->hash),
                glow, found->material.diffuse);
            ++logged;
        }
        found->material.emissive = glow;
        return;
    }
    if (!depthPass) {
        const auto [alphaTexture, alphaRef] = ReadRtCutout(device, materialShader->diffuseSampler);
        RtLink::Material material;
        if (rtBounce || rtReflections || rtLampLight || rtView == 4 || rtView == 5) {
            if (materialShader->diffuseSampler >= 0) material.diffuse = ReadRtTexture(device, materialShader->diffuseSampler);
            if (materialShader->emissiveSampler >= 0) material.emissive = ReadRtTexture(device, materialShader->emissiveSampler);
        }
        // Most of FEAR's materials have a black placeholder bound for their emissive map: such a map emits nothing
        // and must not make the surface an emitter (in game every textured hit was one)
        if (material.emissive) {
            const auto emissive = rtLink.textures.find(material.emissive);
            if (emissive == rtLink.textures.end() || !emissive->second.emits) material.emissive = 0;
        }
        if (!material.diffuse && !material.emissive && !alphaTexture) return;
        if (material.diffuse && (rtReflections || rtView == 5)) {
            material.ambient = ReadRtAmbientColor(device);
            if (materialShader->specularSampler >= 0) material.specular = ReadRtTexture(device, materialShader->specularSampler, true);
        }
        auto& ranges = rtLink.materials[rt_scene::MaterialRangeKey(instance)];
        const auto found = std::find_if(ranges.begin(), ranges.end(), [&](const auto& range) {
            return range.start == start && range.triangles == count;
        });
        const RtLink::MaterialRange range{start, count, material, alphaTexture, alphaRef};
        if (found == ranges.end()) ranges.push_back(range);
        else *found = range;
        return;
    }

    const auto& vertexMetadata = *metadata;
    instance.skinned = vertexMetadata.skinned || scaleRegister == 76;

    IDirect3DVertexDeclaration9* declaration = nullptr;
    bool weights = false, indexed = false;
    int weightType = -1, indexType = -1;
    if (SUCCEEDED(IDirect3DDevice9_GetVertexDeclaration(device, &declaration)) && declaration) {
        D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1]{};
        UINT elementCount = MAXD3DDECLLENGTH + 1;
        if (SUCCEEDED(IDirect3DVertexDeclaration9_GetDeclaration(declaration, elements, &elementCount))) {
            for (UINT i = 0; i < elementCount && elements[i].Stream != 0xff; ++i) {
                const auto& element = elements[i];
                if (element.Usage == D3DDECLUSAGE_POSITION && element.UsageIndex == 0 && element.Stream == 0 &&
                    (element.Type == D3DDECLTYPE_FLOAT3 || element.Type == D3DDECLTYPE_FLOAT4)) {
                    instance.position.offset = element.Offset;
                    instance.position.valid = true;
                }
                if (element.Usage == D3DDECLUSAGE_TEXCOORD && element.UsageIndex == 0 && element.Stream == 0 &&
                    element.Type == D3DDECLTYPE_FLOAT2) {
                    instance.uvOffset = element.Offset;
                    instance.hasUv = true;
                }
                if (element.Usage == D3DDECLUSAGE_BLENDWEIGHT && element.UsageIndex == 0) weightType = element.Type;
                if (element.Usage == D3DDECLUSAGE_BLENDINDICES && element.UsageIndex == 0) indexType = element.Type;
                if (element.Usage == D3DDECLUSAGE_BLENDWEIGHT && element.UsageIndex == 0 && element.Stream == 0 &&
                    element.Type >= D3DDECLTYPE_FLOAT1 && element.Type <= D3DDECLTYPE_FLOAT4) {
                    instance.skin.weightOffset = element.Offset;
                    instance.skin.weightCount = std::uint32_t(element.Type - D3DDECLTYPE_FLOAT1 + 1);
                    weights = true;
                }
                // FEAR's characters pack their weights as D3DCOLOR (stage=rt-skin-reject weight_type=4)
                if (element.Usage == D3DDECLUSAGE_BLENDWEIGHT && element.UsageIndex == 0 && element.Stream == 0 &&
                    (element.Type == D3DDECLTYPE_D3DCOLOR || element.Type == D3DDECLTYPE_UBYTE4N)) {
                    instance.skin.weightOffset = element.Offset;
                    instance.skin.packed = element.Type == D3DDECLTYPE_D3DCOLOR ? rt_scene::SkinLayout::Packed::Color
                                                                                : rt_scene::SkinLayout::Packed::Ubyte4n;
                    weights = true;
                }
                if (element.Usage == D3DDECLUSAGE_BLENDINDICES && element.UsageIndex == 0 && element.Stream == 0 &&
                    (element.Type == D3DDECLTYPE_D3DCOLOR || element.Type == D3DDECLTYPE_UBYTE4)) {
                    instance.skin.indexOffset = element.Offset;
                    indexed = true;
                }
            }
        }
        IDirect3DVertexDeclaration9_Release(declaration);
    }
    if (!instance.position.valid) ++rtGather.noPosition;

    if (instance.hasUv) {
        const auto [texture, reference] = ReadRtCutout(device, depthDiffuseSlot);
        if (texture) {
            instance.alphaTexture = texture;
            instance.alphaRef = reference;
        }
    }

    if (FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertexMetadata.objectToClip, &instance.objectToClip[0][0], 4))) {
        ++rtGather.noMatrix;
        return;
    }
    if (vertexMetadata.objectToWorld >= 0)
        instance.hasWorld = SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertexMetadata.objectToWorld,
            &instance.objectToWorld[0][0], 3));
    // Characters: their bones, three registers each, for the skinning the scene's payload does
    float bones[96][4];
    const bool skinnable = instance.skinned && weights && indexed && vertexMetadata.bones >= 0 &&
        vertexMetadata.boneRegisters >= 3 && vertexMetadata.boneRegisters <= 96 && vertexMetadata.boneRegisters % 3 == 0 &&
        SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertexMetadata.bones, &bones[0][0], vertexMetadata.boneRegisters));
    if (skinnable) {
        instance.skin.valid = true;
        instance.boneRegisters = std::uint32_t(vertexMetadata.boneRegisters);
    } else if (instance.skinned) {
        const int bonesAt = vertexMetadata.bones, boneRegisters = vertexMetadata.boneRegisters;
        ++(!weights ? rtGather.skinNoWeights : !indexed ? rtGather.skinNoIndices : bonesAt < 0 ? rtGather.skinNoBones :
            (boneRegisters < 3 || boneRegisters > 96 || boneRegisters % 3) ? rtGather.skinBoneCount : rtGather.skinConstants);
        if (!rtGather.skinRejectLogged) {
            rtGather.skinRejectLogged = true;
            Log("status stage=rt-skin-reject weight_type=%d index_type=%d bones_register=%d bone_registers=%d scale_register=%d "
                "vertex_shader=0x%016llX", weightType, indexType, bonesAt, boneRegisters, scaleRegister,
                static_cast<unsigned long long>(vertexMetadata.hash));
        }
    }
    rtGather.frame.Add(instance, skinnable ? bones : nullptr);
}

void RtSceneEndFrame()
{
    const ULONGLONG now = GetTickCount64();
    static ULONGLONG lastMemoryLog = 0;
    static unsigned framesSinceMemoryLog = 0;
    ++framesSinceMemoryLog;
    if (!lastMemoryLog || now - lastMemoryLog >= 10000) {
        const auto memory = process_memory::Read();
        std::size_t alphaBytes = 0;
        for (const auto& entry : rtLink.alphaTextures) alphaBytes += entry.second.image.texels.capacity();
        const double fps = lastMemoryLog ? framesSinceMemoryLog * 1000.0 / double(now - lastMemoryLog) : 0.0;
        Log("status stage=memory process=fear pid=%lu private_mib=%.1f working_set_mib=%.1f handles=%lu fps=%.1f "
            "epoch=%u pose_slots=%llu alpha_cache_mib=%.1f color_cache_mib=%.1f",
            GetCurrentProcessId(), memory.privateMiB, memory.workingSetMiB, memory.handles, fps, rtLink.epoch,
            static_cast<unsigned long long>(rtLink.bodySerial), double(alphaBytes) / process_memory::BytesPerMiB,
            double(rtLink.textureCacheBytes) / process_memory::BytesPerMiB);
        lastMemoryLog = now;
        framesSinceMemoryLog = 0;
    }
    if (!buffer_census::copyBuffers) return;
    fsr_live::Matrix clipToWorld{};
    bool camera = false;
    if (live.cameraSeen) {
        fsr_live::Matrix objectToClip{}, objectToWorld{};
        objectToWorld[3][3] = 1;
        for (unsigned r = 0; r < 4; ++r)
            for (unsigned c = 0; c < 4; ++c) {
                objectToClip[r][c] = live.camera.objectToClip[r][c];
                if (r < 3) objectToWorld[r][c] = live.camera.objectToWorld[r][c];
            }
        try {
            clipToWorld = fsr_live::Inverse(fsr_live::Multiply(objectToClip, fsr_live::Inverse(objectToWorld)));
            camera = true;
        } catch (const std::runtime_error&) {
        }
    }
    rtGather.noCamera += !camera;
    if (rtGather.sampling) {
        // Where the largest copies are drawn: by the depth pass or not, with which shaders
        rtGather.sampling = false;
        std::uint64_t allTriangles = 0, depthTriangles = 0;
        for (const auto& sample : rtGather.samples) {
            allTriangles += sample.triangles;
            if (sample.depthPass) depthTriangles += sample.triangles;
        }
        Log("status stage=rt-scene-sample-frame draws=%zu triangles=%llu depth_pass_triangles=%llu",
            rtGather.samples.size(), (unsigned long long)allTriangles, (unsigned long long)depthTriangles);
        for (const auto& [buffer, size] : buffer_census::store.Largest(4)) {
            unsigned draws = 0, depthDraws = 0;
            std::uint64_t triangles = 0, depthTriangles = 0;
            std::vector<std::pair<std::uint64_t, std::uint64_t>> shaders;
            for (const auto& sample : rtGather.samples) {
                if (sample.vertexBuffer != buffer) continue;
                ++draws;
                triangles += sample.triangles;
                if (sample.depthPass) {
                    ++depthDraws;
                    depthTriangles += sample.triangles;
                }
                const std::pair pair{sample.vertexShader, sample.pixelShader};
                if (shaders.size() < 6 && std::find(shaders.begin(), shaders.end(), pair) == shaders.end()) shaders.push_back(pair);
            }
            std::string names;
            for (const auto& [vs, ps] : shaders) {
                char text[48];
                std::snprintf(text, sizeof(text), " %016llX/%016llX", (unsigned long long)vs, (unsigned long long)ps);
                names += text;
            }
            Log("status stage=rt-scene-buffer kb=%zu draws=%u triangles=%llu depth_pass_draws=%u depth_pass_triangles=%llu "
                "shaders(vs/ps):%s", size / 1024, draws, (unsigned long long)triangles, depthDraws,
                (unsigned long long)depthTriangles, names.empty() ? " none" : names.c_str());
        }
        rtGather.samples.clear();
    }
    if (rtGather.sampleNext) {
        rtGather.sampleNext = false;
        rtGather.sampling = true;
    }
    rtGather.last = rtGather.frame.Finish(buffer_census::store, camera ? &clipToWorld : nullptr);
    ++rtGather.frames;

    if (now - rtGather.lastLog < 10000 || !rtGather.depthDraws) return;
    rtGather.lastLog = now;
    rtGather.sampleNext = true;
    Log("status stage=rt-scene-draws depth_pass=%u not_triangle_list=%u no_buffers=%u no_matrix=%u", rtGather.depthDraws,
        rtGather.notTriangleList, rtGather.noBuffers, rtGather.noMatrix);
    rtGather.depthDraws = rtGather.notTriangleList = rtGather.noBuffers = rtGather.noMatrix = 0;
    Log("status stage=rt-skinned unskinnable: no_weights=%u no_indices=%u no_bones=%u bone_count=%u bone_constants=%u; "
        "payload: no_world=%u no_bones=%u extract_failed=%u over_budget=%u sent=%u reused=%u far=%u near_eye=%u kept_bodies=%u bodies=%zu",
        rtGather.skinNoWeights, rtGather.skinNoIndices, rtGather.skinNoBones, rtGather.skinBoneCount, rtGather.skinConstants,
        rtLink.skinNoWorld, rtLink.skinNoBones, rtLink.skinExtract, rtLink.skinBudget, rtLink.skinSent, rtLink.skinReused,
        rtLink.skinFar, rtLink.skinNearEye, rtLink.skinKept, rtLink.bodies.size());
    rtGather.skinNoWeights = rtGather.skinNoIndices = rtGather.skinNoBones = rtGather.skinBoneCount = rtGather.skinConstants = 0;
    rtLink.skinNoWorld = rtLink.skinNoBones = rtLink.skinExtract = rtLink.skinBudget = rtLink.skinSent = 0;
    rtLink.skinReused = rtLink.skinFar = rtLink.skinNearEye = rtLink.skinKept = 0;
    Log("status stage=rt-ambient-only copies=%u over_ambient=%.2f bounce_strength=%.2f", rtAmbientOnlyCopies, rtBounceOverAmbient,
        rtBounceStrength);
    rtAmbientOnlyCopies = 0;

    const auto& stats = rtGather.last;
    Log("status stage=rt-scene frames=%u no_camera=%u instances=%u skinned=%u world_shader=%u world_camera=%u "
        "world_missing=%u geometries=%u usable=%u triangles=%llu usable_triangles=%llu unique_triangles=%llu "
        "copies=%zu copies_mb=%.1f dropped=%u no_position_draws=%u",
        rtGather.frames, rtGather.noCamera, stats.instances, stats.skinned, stats.worldFromShader, stats.worldFromCamera,
        stats.worldMissing, stats.geometries, stats.usableGeometries, (unsigned long long)stats.triangles,
        (unsigned long long)stats.usableTriangles, (unsigned long long)stats.uniqueTriangles, buffer_census::store.Count(),
        double(buffer_census::store.Bytes()) / (1024.0 * 1024.0), rtGather.frame.Dropped(), rtGather.noPosition);
    std::string problems;
    for (unsigned i = 1; i < unsigned(rt_scene::Problem::Count); ++i)
        if (stats.problems[i])
            problems += std::string(" ") + rt_scene::ProblemName(rt_scene::Problem(i)) + "=" + std::to_string(stats.problems[i]);
    if (!problems.empty()) Log("status stage=rt-scene-problems%s", problems.c_str());
    if (rtLink.view) {
        const auto& header = *reinterpret_cast<const rt_link::Header*>(rtLink.view);
        char message[sizeof(header.message) + 1]{};
        std::memcpy(message, header.message, sizeof(header.message));
        static const char* states[] = {"starting", "unsupported", "ready", "failed"};
        Log("status stage=rt-link payloads=%u epoch=%u epochs=%u level_parts=%zu sent_geometries=%zu last_skinned=%u last_geometries=%u "
            "last_kb=%zu last_instances=%u deferred=%u helper=%s seen=%u bottom_levels=%u bottom_mb=%.1f helper_triangles=%llu "
            "top_instances=%u helper_ms=%.3f alpha_sent=%u alpha_unreadable=%u lamps=%u shadow_lamps=%u "
            "materials=%zu emissive_materials=%zu emitters=%u textures=%zu projector_masks=%u message=\"%s\"",
            rtLink.payloads, rtLink.epoch, rtLink.epochs, rtLink.level.size(),
            rtLink.sent.size(), rtLink.lastSkinned, rtLink.lastGeometries, rtLink.lastBytes / 1024, rtLink.lastInstances, rtLink.deferred,
            unsigned(header.state) < 4 ? states[unsigned(header.state)] : "?", header.seenSerial, header.blasCount,
            double(header.blasBytes) / 1048576.0, (unsigned long long)header.triangles, header.instancesBuilt, header.buildMs, rtLink.alphaSent,
            rtLink.alphaUnreadable, header.lightCount, rtShadowLightCount, rtLink.boundMaterials.size(),
            static_cast<std::size_t>(std::count_if(rtLink.boundMaterials.begin(), rtLink.boundMaterials.end(), [](const auto& entry) {
                const auto texture = rtLink.textures.find(entry.second.emissive);
                return texture != rtLink.textures.end() && texture->second.hasColor;
            })), header.emitterCount, rtLink.sentTextures.size(),
            static_cast<unsigned>(std::count_if(header.lights, header.lights + header.lightCount,
                [](const auto& light) { return light.texture != 0; })), message);
        Log("status stage=rt-props kept=%zu removed=%u hidden=%u depth_reads=%u depth_busy=%u", rtLink.props.size(), rtLink.propsRemoved,
            rtLink.propsHidden, propDepth.reads, propDepth.busy);
        Log("status stage=rt-lights registry=%zu kept=%u moving=%zu sent=%u sent_drawn=%u sent_registry=%u radius=%.0f "
            "moved_ever=%u free_slots=%zu next_slot=%u engine=%zu engine_objects=%u engine_censuses=%u fills=%zu sent_fills=%zu",
            rtLink.levelLights.size(), rtLink.lightsKept,
            static_cast<std::size_t>(std::count_if(rtLink.levelLights.begin(), rtLink.levelLights.end(),
                [](const auto& entry) { return entry.moving; })),
            rtLink.lightsSent, rtLink.lightsDrawnSent, rtLink.lightsSent - rtLink.lightsDrawnSent, rtLightRadius,
            rtLink.lightsMoved, rtLink.freeLightSlots.size(), rtLink.nextLightSlot,
            static_cast<std::size_t>(std::count_if(rtLink.levelLights.begin(), rtLink.levelLights.end(),
                [](const auto& entry) { return entry.engine; })),
            light_scan::engine::objects.load(std::memory_order_relaxed), light_scan::engine::censuses.load(std::memory_order_relaxed),
            static_cast<std::size_t>(std::count_if(rtLink.levelLights.begin(), rtLink.levelLights.end(),
                [](const auto& entry) { return (entry.light.flags & rt_link::LightFill) != 0; })),
            static_cast<std::size_t>(std::count_if(header.lights, header.lights + header.lightCount,
                [](const auto& light) { return (light.flags & rt_link::LightFill) != 0; })));
    } else if (rtLink.failed) {
        Log("status stage=rt-link failed=1");
    }
    // One placed instance as a sanity check of the derived matrices: its translation in game units
    for (const auto& instance : rtGather.frame.Last())
        if (instance.hasWorld && !instance.skinned) {
            Log("status stage=rt-scene-sample translation=%.1f,%.1f,%.1f triangles=%u stride=%u position_offset=%u",
                instance.objectToWorld[0][3], instance.objectToWorld[1][3], instance.objectToWorld[2][3],
                instance.triangleCount, instance.stride, instance.position.offset);
            break;
        }
}

// Universal dx12-render-helper DXR scene transport (RayTracingSceneProtocol / RenderScene::Packet).
// Converts F.E.A.R. world space (Y-up, 100 units = 1 m) to helper world space (Z-up, meters)
// via the pure right-handed rotation + uniform scale R = 0.01 * RotX(+90 deg):
//   (x, y, z)_FEAR -> (0.01 * x, -0.01 * z, 0.01 * y)_helper
struct UniversalRtScene {
    HANDLE mapping = nullptr;
    RayTracingSceneProtocol::Shared* packet = nullptr;
    std::uint32_t serial = 0;
    std::uint32_t frameIndex = 0;
    std::uint32_t epoch = 1;
    std::uint64_t erasures = 0;
    struct GeomBounds { float center[3]; float extent[3]; };
    // The helper pins a BLAS only while at least one instance references it.
    // A gap in submissions lets it evict the mesh, even within the same level.
    struct MeshUse {
        std::uint32_t lastSerial = 0;
        bool resident = false;
    };
    std::unordered_map<std::uint64_t, MeshUse> meshes;
    std::unordered_set<std::uint64_t> invalidMeshes;
    std::uint32_t returnedMeshes = 0, unconfirmedMeshes = 0;
    std::unordered_map<std::uint64_t, GeomBounds> geometryBounds;
    std::unordered_map<std::uint64_t, std::uint32_t> textureSlots;
    std::unordered_map<std::uint32_t, std::uint32_t> panelSlots;
    std::array<std::uint32_t, RenderScene::TextureTierCount> nextTierSlot{};
    std::vector<std::uint32_t> packedUvs;
    std::vector<std::uint32_t> rgbaScratch;
    std::uint64_t nextSkinPoseId = 1;
    bool hasPrevWorldToClip = false;
    fsr_live::Matrix prevWorldToClipHelper{};
    float prevJitter[2]{};
    bool loggedReady = false;
    bool loggedStatus = false;
    std::uint32_t lastLoggedFrame = 0;
    std::uint32_t lastInstances = 0;
    std::uint32_t lastLights = 0;
    std::uint32_t cutoutLampSlot = 0;
    std::uint32_t lastNewMeshes = 0;
};
UniversalRtScene rtUniversal;

bool EnsureUniversalRtScene()
{
    if (rtUniversal.packet) return true;
    wchar_t name[96]{};
    RayTracingSceneProtocol::MappingName(name, GetCurrentProcessId());
    const std::uint64_t size = sizeof(RayTracingSceneProtocol::Shared);
    rtUniversal.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>(size >> 32), static_cast<DWORD>(size & 0xffffffffu), name);
    if (!rtUniversal.mapping) {
        Log("error stage=dxr-scene-mapping err=%lu", static_cast<unsigned long>(GetLastError()));
        return false;
    }
    rtUniversal.packet = static_cast<RayTracingSceneProtocol::Shared*>(
        MapViewOfFile(rtUniversal.mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RayTracingSceneProtocol::Shared)));
    if (!rtUniversal.packet) {
        Log("error stage=dxr-scene-map err=%lu", static_cast<unsigned long>(GetLastError()));
        CloseHandle(rtUniversal.mapping);
        rtUniversal.mapping = nullptr;
        return false;
    }
    std::memset(rtUniversal.packet, 0, sizeof(RayTracingSceneProtocol::Shared));
    rtUniversal.packet->Signature = RenderScene::Magic;
    Log("status stage=dxr-scene-mapping-ready bytes=%zu", sizeof(RayTracingSceneProtocol::Shared));
    return true;
}

bool UniversalRtRequested()
{
    return rtReflections || rtBounce || rtAmbientOcclusion || rtLampShadows;
}

IDirect3DTexture9* RtReflectionTargetForFrame(IDirect3DDevice9* device, bool wanted, UINT width, UINT height)
{
    auto& copy = rtReflectionCopy;
    const bool ready = wanted && !copy.failed && rtUniversal.packet &&
        rtUniversal.packet->Result == RenderScene::Status::Ready && rtUniversal.packet->BuiltInstances > 0;
    if (!ready) {
        copy.copies = 0;
        return nullptr;
    }
    if (copy.device != device || copy.width != width || copy.height != height || copy.format != D3DFMT_A16B16G16R16F)
        ReleaseRtCopy(copy);
    if (!copy.texture) {
        const HRESULT created = IDirect3DDevice9_CreateTexture(device, width, height, 1, D3DUSAGE_RENDERTARGET,
            D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &copy.texture, nullptr);
        if (FAILED(created)) {
            Log("error stage=rt-copy-texture name=%s hresult=0x%08X", copy.name, unsigned(created));
            copy.texture = nullptr;
            copy.failed = true;
            return nullptr;
        }
        copy.device = device;
        copy.width = width;
        copy.height = height;
        copy.format = D3DFMT_A16B16G16R16F;
        Log("status stage=rt-copy name=%s size=%ux%u", copy.name, width, height);
    }
    return copy.texture;
}

void RtWriteUniversalPacket(const fsr_live::Camera& camera, bool reset, bool hasDiffuseGuide, bool hasReflectionTarget)
{
    if (!EnsureUniversalRtScene()) return;
    auto& packet = *rtUniversal.packet;
    if (packet.Result == RenderScene::Status::Unsupported || packet.Result == RenderScene::Status::Failed) {
        if (!rtUniversal.loggedStatus) {
            rtUniversal.loggedStatus = true;
            Log("error stage=dxr-scene-status result=%u", static_cast<unsigned>(packet.Result));
        }
        return;
    }
    if (packet.Result == RenderScene::Status::Ready && !rtUniversal.loggedReady) {
        rtUniversal.loggedReady = true;
        Log("status stage=dxr-scene-ready built_instances=%u resident_meshes=%u dxr_gpu_us=%u",
            packet.BuiltInstances, packet.ResidentMeshes, packet.DxrGpuUs);
    }

    auto& store = buffer_census::store;
    if (const auto erasures = store.Erasures(); erasures != rtUniversal.erasures) {
        rtUniversal.erasures = erasures;
        ++rtUniversal.epoch;
        rtUniversal.meshes.clear();
        rtUniversal.invalidMeshes.clear();
        rtUniversal.geometryBounds.clear();
        rtUniversal.textureSlots.clear();
        rtUniversal.panelSlots.clear();
        rtUniversal.cutoutLampSlot = 0;
        rtUniversal.nextTierSlot = {};
        rtLink.level.clear();
        rtLink.props.clear();
        rtLink.bodies.clear();
        rtLink.bodySerial = 0;
        rtLink.skinMeshes.clear();
        rtLink.alphaTextures.clear();
        rtLink.materials.clear();
        rtLink.textures.clear();
        rtLink.textureCacheBytes = 0;
        rtLink.levelLights.clear();
        rtLink.freeLightSlots.clear();
        rtLink.nextLightSlot = 1;
        for (auto& light : rtFrameLights) light.texture = 0;
    }

    // Derive camera eye in F.E.A.R. world space (cm, Y-up)
    double eyeFear[3]{};
    try {
        const auto invVp = fsr_live::Inverse(camera.viewProjection);
        for (unsigned i = 0; i < 3; ++i) eyeFear[i] = invVp[i][2] / invVp[3][2];
    } catch (const std::runtime_error&) {
        return;
    }
    if (!std::isfinite(eyeFear[0]) || !std::isfinite(eyeFear[1]) || !std::isfinite(eyeFear[2])) return;
    std::copy_n(eyeFear, 3, rtLink.lastEye);
    rtLink.lastEyeKnown = true;

    // Convert WorldToClip_fear -> WorldToClip_helper = (WorldToClip_fear * R_inv) * 0.01
    // where R_inv(X, Y, Z) = (100*X, 100*Z, -100*Y). Dividing the homogeneous matrix by 100 keeps
    // NDC/depth identical while making |WorldToClip[3].xyz| == 1 so dx12-render-helper and NRD
    // measure linear viewDepth in meters instead of centimeters.
    fsr_live::Matrix worldToClipHelper{};
    for (unsigned r = 0; r < 4; ++r) {
        worldToClipHelper[r][0] =  camera.viewProjection[r][0];
        worldToClipHelper[r][1] = -camera.viewProjection[r][2];
        worldToClipHelper[r][2] =  camera.viewProjection[r][1];
        worldToClipHelper[r][3] =  0.01 * camera.viewProjection[r][3];
    }
    const double eyeHelper[3] = {
         0.01 * eyeFear[0],
        -0.01 * eyeFear[2],
         0.01 * eyeFear[1],
    };

    // RelativeWorldToClip_helper = WorldToClip_helper * T(eyeHelper)
    fsr_live::Matrix relWorldToClip = worldToClipHelper;
    for (unsigned r = 0; r < 4; ++r) {
        relWorldToClip[r][3] += worldToClipHelper[r][0] * eyeHelper[0]
                              + worldToClipHelper[r][1] * eyeHelper[1]
                              + worldToClipHelper[r][2] * eyeHelper[2];
    }
    fsr_live::Matrix clipToRelWorld{};
    try {
        clipToRelWorld = fsr_live::Inverse(relWorldToClip);
    } catch (const std::runtime_error&) {
        return;
    }

    const bool historyValid = !reset && rtUniversal.hasPrevWorldToClip;
    fsr_live::Matrix relWorldToPrevClip = historyValid ? rtUniversal.prevWorldToClipHelper : worldToClipHelper;
    for (unsigned r = 0; r < 4; ++r) {
        relWorldToPrevClip[r][3] += relWorldToPrevClip[r][0] * eyeHelper[0]
                                  + relWorldToPrevClip[r][1] * eyeHelper[1]
                                  + relWorldToPrevClip[r][2] * eyeHelper[2];
    }

    // Prepare FrameData budget before AppendTexture validates slots
    auto& frame = packet.Frame;
    std::memset(&frame, 0, sizeof(frame));
    frame.BlasBudgetMiB = 512u;
    packet.TextureBytes = 0;

    // Commit a slot only after its data fits. A full packet is retried next frame.
    const auto uploadTexture = [&](std::uint32_t w, std::uint32_t h, std::uint32_t flags,
                                   const std::vector<std::uint32_t>& pixels) -> std::uint32_t {
        if (!w || !h) return 0u;
        const std::uint32_t side = std::max(w, h);
        for (std::uint32_t t = 0; t < RenderScene::TextureTierCount; ++t) {
            const auto tier = RenderScene::TextureTier(t);
            if (side > RenderScene::TextureSide(tier)) continue;
            const std::uint32_t limit = RenderScene::TextureSlots(frame.BlasBudgetMiB, tier);
            if (rtUniversal.nextTierSlot[t] >= limit) continue;
            const std::uint32_t slot = RenderScene::TextureBase(tier) + 1u + rtUniversal.nextTierSlot[t];
            const RenderScene::TextureRecord rec{slot, w, h, flags};
            if (!RenderScene::AppendTexture(packet, rec, RenderScene::Raw(pixels))) return 0u;
            ++rtUniversal.nextTierSlot[t];
            return slot;
        }
        return 0u;
    };

    // A black diffuse map is valid. Only emission detection should reject it.
    const auto ensureColorSlot = [&](std::uint32_t texId, std::uint32_t alphaId = 0u) -> std::uint32_t {
        if (!texId && !alphaId) return 0u;
        const std::uint64_t key = (std::uint64_t(alphaId) << 32) | texId;
        if (const auto it = rtUniversal.textureSlots.find(key); it != rtUniversal.textureSlots.end())
            return it->second;
        const auto found = rtLink.textures.find(texId);
        const auto* color = found != rtLink.textures.end() && found->second.read ? &found->second : nullptr;
        if (color && ((color->record.faces & ~rt_link::TextureSrgb) != 1u || color->pixels.empty() ||
            color->pixels.size() != std::size_t(color->record.width) * color->record.height)) color = nullptr;
        const auto flags = color && (color->record.faces & rt_link::TextureSrgb) ? RenderScene::TextureFlags::Srgb : 0u;
        if (!alphaId) {
            if (!color) return 0u;
            const auto slot = uploadTexture(color->record.width, color->record.height, flags, color->pixels);
            if (slot) rtUniversal.textureSlots.emplace(key, slot);
            return slot;
        }

        // Cutout coverage and shading sample the same slot. Keep the diffuse
        // RGB even when the alpha mask was captured at a different mip.
        const auto mask = rtLink.alphaTextures.find(alphaId);
        if (mask == rtLink.alphaTextures.end() || !mask->second.readable) return 0u;
        auto& img = mask->second.image;
        rt_scene::HalveAlphaByMaximum(img, rt_link::MaxTextureSide);
        const std::size_t count = std::size_t(img.width) * img.height;
        if (!count || img.texels.size() < count ||
            packet.TextureBytes + sizeof(RenderScene::TextureRecord) + count * sizeof(std::uint32_t) > RenderScene::TextureCapacity)
            return 0u;
        auto& rgba = rtUniversal.rgbaScratch;
        rgba.resize(count);
        for (unsigned y = 0; y < img.height; ++y) {
            for (unsigned x = 0; x < img.width; ++x) {
                const auto i = std::size_t(y) * img.width + x;
                std::uint32_t rgb = 0x00b4b4b4u;
                if (color) {
                    const auto u = (2 * x + 1) * color->record.width / (2 * img.width);
                    const auto v = (2 * y + 1) * color->record.height / (2 * img.height);
                    rgb = color->pixels[v * color->record.width + u] & 0x00ffffffu;
                }
                rgba[i] = rgb | (std::uint32_t(img.texels[i]) << 24);
            }
        }
        const auto slot = uploadTexture(img.width, img.height, flags, rgba);
        if (slot) rtUniversal.textureSlots.emplace(key, slot);
        return slot;
    };

    // The fluorescent diffuser and the dark metal rim share a diffuse
    // texture. Build a linear emission mask once, leaving the base map intact.
    const auto ensurePanelSlot = [&](std::uint32_t texId) -> std::uint32_t {
        if (const auto it = rtUniversal.panelSlots.find(texId); it != rtUniversal.panelSlots.end()) return it->second;
        const auto it = rtLink.textures.find(texId);
        if (it == rtLink.textures.end() || it->second.pixels.empty()) return 0u;
        const auto& tex = it->second;
        if (tex.record.width < 4 || tex.record.height < 4) return 0u;
        auto& mask = rtUniversal.rgbaScratch;
        mask.resize(tex.pixels.size());
        std::size_t bright = 0;
        for (std::size_t i = 0; i < mask.size(); ++i) {
            const auto rgb = tex.pixels[i];
            const unsigned r = rgb & 255u, g = (rgb >> 8) & 255u, b = (rgb >> 16) & 255u;
            // Captured diffuse values are 157-185 on the lit face and
            // about 115 on adjacent ceiling tiles, in encoded RGB bytes.
            const float level = float(std::min({r, g, b}));
            const float weight = detail_texture::Smoothstep(132.0f, 170.0f, level);
            if (weight > 0.5f) ++bright;
            const auto channel = [weight](unsigned c) {
                return unsigned(std::lround(weight * std::min(255.0f, float(c) * 1.4f)));
            };
            mask[i] = rt_color::Rgba(channel(r), channel(g), channel(b));
        }
        // Reject incidental highlights and vents. Cache classification failures
        // separately from packet overflow, which should retry on the next frame.
        if (bright * 5 < mask.size()) {
            rtUniversal.panelSlots.emplace(texId, 0u);
            return 0u;
        }
        const auto slot = uploadTexture(tex.record.width, tex.record.height, 0u, mask);
        if (slot) rtUniversal.panelSlots.emplace(texId, slot);
        return slot;
    };

    struct ResolvedMat {
        std::uint32_t diffuseSlot = 0, panelSlot = 0;
        std::uint32_t ambientRgb8 = 0x00888888u;
        float emissiveStrength = 0.0f;
        bool cutout = false;
        bool emissive = false;
    };

    // Gather active F.E.A.R. level lights early so ceiling lamp fixtures can be promoted to emissive emitters
    auto& candidates = rtLink.lightCandidates;
    candidates.clear();
    const std::size_t shadowEligible = UpdateLevelLights(candidates, eyeFear);

    // Serialize new geometries & all instances into RenderScene::Packet
    // Evaluate has completed for the previous packet. New uploads need an explicit
    // acknowledgement. Existing placements keep their BLAS across consecutive packets.
    auto& meshes = rtUniversal.meshes;
    const auto serial = rtUniversal.serial + 1u;
    if (packet.SeenSerial == rtUniversal.serial && packet.Result == RenderScene::Status::Ready) {
        for (std::uint32_t i = 0; i < std::min(packet.MeshResultCount, RenderScene::MaxNewMeshes); ++i) {
            const auto& result = packet.MeshResults[i];
            if (auto it = meshes.find(result.Id); it != meshes.end()) {
                it->second.resident = result.Resident != 0;
                // UINT32_MAX means the mesh cannot be built even with a free budget.
                if (!result.Resident && result.RequiredBytes == UINT32_MAX)
                    rtUniversal.invalidMeshes.insert(result.Id);
            }
        }
    } else {
        meshes.clear();
    }
    std::erase_if(meshes, [&](const auto& entry) {
        if (!entry.second.resident) ++rtUniversal.unconfirmedMeshes;
        return !entry.second.resident || entry.second.lastSerial != rtUniversal.serial;
    });
    std::size_t geomCursor = 0;
    std::uint32_t newMeshes = 0;
    std::uint32_t instCount = 0;
    bool hasAnyEmissive = false;
    std::uint32_t blackDiffuse = 0, missingDiffuse = 0, litPanels = 0;

    using Bounds = UniversalRtScene::GeomBounds;
    const auto worldBounds = [](const Bounds& b, const rt_scene::Instance& inst, bool isLevel) {
        if (isLevel) return b;
        Bounds box{};
        for (unsigned a = 0; a < 3; ++a) {
            box.center[a] = inst.objectToWorld[a][3];
            for (unsigned k = 0; k < 3; ++k) {
                box.center[a] += inst.objectToWorld[a][k] * b.center[k];
                box.extent[a] += std::abs(inst.objectToWorld[a][k]) * b.extent[k];
            }
        }
        return box;
    };
    const auto distanceToBoxSq = [](const Bounds& box, const auto& point) {
        float d2 = 0.0f;
        for (unsigned a = 0; a < 3; ++a) {
            const float out = std::max(0.0f, std::abs(box.center[a] - float(point[a])) - box.extent[a]);
            d2 += out * out;
        }
        return d2;
    };

    // Thin wire can fall between half-resolution lighting samples. Spend one
    // full-resolution shadow ray on the strongest drawn lamp reaching a nearby
    // cutout. The registry also contains off-screen lamps and unshadowed fills.
    const rt_link::Light* cutoutLamp = nullptr;
    float bestCutoutPower = 0.0f;
    unsigned cutouts = 0;
    const auto considerCutout = [&](const rt_scene::Instance& inst, bool isLevel) {
        ++cutouts;
        if (!rtLampShadows || !shadowEligible) return;
        const auto bounds = rtUniversal.geometryBounds.find(rt_scene::GeometryKey(inst));
        if (bounds == rtUniversal.geometryBounds.end()) return;
        const auto box = worldBounds(bounds->second, inst, isLevel);
        const float eyeDistanceSq = distanceToBoxSq(box, eyeFear);
        if (eyeDistanceSq > 500.0f * 500.0f) return;
        for (std::size_t i = 0; i < shadowEligible && i < RenderScene::MaxLights; ++i) {
            const auto& lamp = candidates[i];
            if (lamp.type == rt_link::Spot || !(lamp.inverseRadius > 0.0f)) continue;
            const float range = 1.0f - distanceToBoxSq(box, lamp.position) * lamp.inverseRadius * lamp.inverseRadius;
            if (range <= 0.0f) continue;
            const float peak = std::max({lamp.color[0], lamp.color[1], lamp.color[2]});
            // Avoid switching between similarly bright lamps as the camera sways.
            const float retain = lamp.slot && lamp.slot == rtUniversal.cutoutLampSlot ? 1.15f : 1.0f;
            const float power = retain * peak * range * range / (1.0f + eyeDistanceSq * 0.0001f);
            if (power > bestCutoutPower) {
                cutoutLamp = &lamp;
                bestCutoutPower = power;
            }
        }
    };

    // A hanging lamp's cube projector sits inside its shade. The shade may
    // share a single draw with the long stem, so match the bottom of the
    // bounds to the bulb and derive the clearance from the horizontal span.
    std::array<float, RenderScene::MaxLights> housingRadius{};
    const auto considerShade = [&](const Bounds& box) {
        const auto& [center, extent] = box;
        const float radius = std::max(extent[0], extent[2]);
        if (radius < 25.0f || radius > 90.0f || std::min(extent[0], extent[2]) < 0.75f * radius ||
            extent[1] > 110.0f) return;
        for (std::size_t i = 0; i < candidates.size() && i < housingRadius.size(); ++i) {
            const auto& light = candidates[i];
            if (light.type != rt_link::Cube || (light.flags & rt_link::LightFill)) continue;
            const float dx = center[0] - light.position[0], dz = center[2] - light.position[2];
            const float bottom = center[1] - extent[1] - light.position[1];
            if (dx * dx + dz * dz > 15.0f * 15.0f || bottom < -30.0f || bottom > 15.0f) continue;
            // Quantize the gap to keep tiny changes in the swinging lamp's
            // transform from invalidating the lighting history every frame.
            const float metres = std::clamp(std::ceil(radius / 5.0f) * 0.05f, 0.35f, 0.75f);
            housingRadius[i] = std::max(housingRadius[i], metres);
        }
    };

    // Keep the live DXR override proportional for both kinds of emitters.
    // BounceEmissive controls maps and display faces independently of fixtures.
    const int emissionMilli = live_server::dxrEmissiveScaleMilli.load(std::memory_order_relaxed);
    const float fixtureEmission = float(emissionMilli) / 1000.0f;
    const float materialEmission = rtBounceEmissive * (float(emissionMilli) / live_server::DefaultDxrEmissiveScaleMilli);
    // Saturated blue and green diffuse maps also occur on ordinary props.
    // Measure the draw in its own axes so a tipped vending machine or a
    // rotated monitor keeps the same dimensions (full lengths in cm).
    const auto displayShape = [](const Bounds& b, const rt_scene::Instance& inst) {
        std::array<float, 3> size{};
        for (unsigned axis = 0; axis < 3; ++axis) {
            float scaleSq = 0.0f;
            for (const auto& row : inst.objectToWorld) scaleSq += row[axis] * row[axis];
            size[axis] = 2.0f * b.extent[axis] * std::sqrt(scaleSq);
        }
        std::sort(size.begin(), size.end());
        const auto& [depth, width, length] = size;
        if (width < 18.0f || length < 25.0f || length > 350.0f || length > 3.5f * width) return false;
        // Some vending fronts share a draw with the entire cabinet.
        return depth <= 0.25f * width ||
            (length >= 140.0f && length <= 250.0f && width >= 65.0f && width <= 135.0f && depth <= 110.0f);
    };
    const auto fixtureGlowStrength = [&](const Bounds& box, bool isLevel, bool& panel) -> float {
        const auto& [center, extent] = box;
        const unsigned along = extent[0] > extent[2] ? 0 : 2;
        const unsigned across = 2 - along;
        const bool ceilingStrip = extent[along] >= 40.0f && extent[along] <= 180.0f &&
            extent[across] >= 4.0f && extent[across] <= 30.0f && extent[along] >= 2.5f * extent[across] &&
            extent[1] <= 15.0f;
        // Half-extents in centimetres. The recessed office light is a
        // two-by-one ceiling panel, wider than the narrow strip fixtures.
        panel = extent[1] <= 12.0f && extent[along] >= 60.0f && extent[along] <= 130.0f &&
            extent[across] >= 30.0f && extent[across] <= 65.0f &&
            extent[along] >= 1.65f * extent[across] && extent[along] <= 2.5f * extent[across];
        const bool compactProp = !isLevel && std::max({extent[0], extent[1], extent[2]}) <= 80.0f;
        if (!panel && !ceilingStrip && !compactProp) return 0.0f;
        float best = 0.0f;
        for (const auto& light : candidates) {
            if ((light.flags & rt_link::LightFill) || !(light.inverseRadius > 0.0f)) continue;
            if (panel && (light.flags & rt_link::LightUnstableShadow)) continue;
            const float peak = std::max({light.color[0], light.color[1], light.color[2]});
            if (peak <= 0.05f) continue;
            if (panel) {
                const float dy = center[1] - light.position[1];
                if (dy >= -15.0f && dy <= 120.0f &&
                    std::abs(center[0] - light.position[0]) <= extent[0] + 15.0f &&
                    std::abs(center[2] - light.position[2]) <= extent[2] + 15.0f)
                    best = std::max(best, fixtureEmission * std::min(1.0f, peak));
            } else if (ceilingStrip) {
                const float dy = center[1] - light.position[1];
                const float dx = std::max(0.0f, std::abs(center[0] - light.position[0]) - extent[0]);
                const float dz = std::max(0.0f, std::abs(center[2] - light.position[2]) - extent[2]);
                if (dy >= -15.0f && dy <= 90.0f && dx <= 35.0f && dz <= 35.0f)
                    best = std::max(best, std::clamp(peak * 4.5f, 2.5f, 8.0f));
            } else if (distanceToBoxSq(box, light.position) <= 40.0f * 40.0f) {
                best = std::max(best, std::clamp(peak * 4.0f, 2.0f, 8.0f));
            }
        }
        return best;
    };

    const auto ensureGeometry = [&](const rt_scene::Instance& instance, std::uint64_t& key, ResolvedMat& mat, bool isLevel) -> bool {
        mat = {};
        const std::uint64_t baseKey = key;
        const auto* range = RtMaterialFor(instance);
        const auto material = range ? range->material : RtLink::Material{};
        if (material.ambient) mat.ambientRgb8 = material.ambient & 0x00ffffffu;
        const bool useEmissiveMap = material.emissive && materialEmission > 0.0f;
        const auto colorId = useEmissiveMap ? material.emissive : material.diffuse;
        const auto colorSlot = ensureColorSlot(colorId, instance.alphaTexture);
        // Keep a temporary opaque BLAS distinct so a deferred cutout upload
        // can switch to alpha-tested traversal as soon as the mask arrives.
        if (instance.alphaTexture && !colorSlot) key ^= 0x4f50415155454d53ull;
        mat.diffuseSlot = colorSlot;
        mat.cutout = instance.alphaTexture && colorSlot;
        mat.emissive = useEmissiveMap && colorSlot;
        if (mat.emissive) mat.emissiveStrength = materialEmission;

        bool screenGlow = false;
        bool canGlow = false;
        if (!material.emissive) {
            const auto tex = rtLink.textures.find(material.diffuse);
            if (tex == rtLink.textures.end()) {
                ++missingDiffuse;
            } else if (!tex->second.hasColor) {
                // Zero denotes an unspecified constant in the helper. Use the
                // darkest neutral fallback until the actual black map is ready.
                mat.ambientRgb8 = 0x00010101u;
                if (colorSlot) ++blackDiffuse;
            } else {
                canGlow = colorSlot && !mat.cutout;
                screenGlow = tex->second.screenGlow;
            }
        }

        bool extracted = false;
        auto boundsIt = rtUniversal.geometryBounds.find(baseKey);
        const bool knownGeometry = boundsIt != rtUniversal.geometryBounds.end();
        if (boundsIt == rtUniversal.geometryBounds.end() && canGlow) {
            if (rt_scene::Extract(store, instance, rtLink.positions, rtLink.indices)) {
                extracted = true;
                const std::size_t n = rtLink.positions.size() / 3;
                if (n > 0) {
                    float lo[3]{rtLink.positions[0], rtLink.positions[1], rtLink.positions[2]};
                    float hi[3]{lo[0], lo[1], lo[2]};
                    for (std::size_t v = 1; v < n; ++v) {
                        for (unsigned a = 0; a < 3; ++a) {
                            lo[a] = std::min(lo[a], rtLink.positions[v * 3 + a]);
                            hi[a] = std::max(hi[a], rtLink.positions[v * 3 + a]);
                        }
                    }
                    UniversalRtScene::GeomBounds gb{};
                    for (unsigned a = 0; a < 3; ++a) {
                        gb.center[a] = 0.5f * (lo[a] + hi[a]);
                        gb.extent[a] = 0.5f * (hi[a] - lo[a]);
                    }
                    boundsIt = rtUniversal.geometryBounds.emplace(baseKey, gb).first;
                }
            }
        }
        if (boundsIt != rtUniversal.geometryBounds.end() && (canGlow || !instance.alphaTexture)) {
            const auto box = worldBounds(boundsIt->second, instance, isLevel);
            if (!instance.alphaTexture) considerShade(box);
            bool panel = false;
            const float fixStr = canGlow ? fixtureGlowStrength(box, isLevel, panel) : 0.0f;
            if (fixStr > 0.0f) {
                if (panel) {
                    if (instance.hasUv) mat.panelSlot = ensurePanelSlot(material.diffuse);
                } else {
                    mat.emissive = true;
                }
                mat.emissiveStrength = fixStr;
            }
            if (canGlow && !mat.emissive && !mat.panelSlot && screenGlow && materialEmission > 0.0f &&
                instance.hasUv && displayShape(boundsIt->second, instance)) {
                mat.emissive = true;
                mat.emissiveStrength = std::min(materialEmission * 0.4f, 8.0f);
            }
        }

        const bool emitterGeometry = mat.emissive || mat.panelSlot;
        if (emitterGeometry) key ^= 0x454d495353495645ull;
        if (meshes.contains(key)) return true;
        if (newMeshes >= RenderScene::MaxNewMeshes || rtUniversal.invalidMeshes.contains(key)) return false;
        if (!extracted && !rt_scene::Extract(store, instance, rtLink.positions, rtLink.indices)) return false;
        const auto vertexCount = static_cast<std::uint32_t>(rtLink.positions.size() / 3);
        const auto indexCount = static_cast<std::uint32_t>(rtLink.indices.size());
        if (!vertexCount || !indexCount || (indexCount % 3) != 0) return false;
        if (boundsIt == rtUniversal.geometryBounds.end()) {
            float lo[3]{rtLink.positions[0], rtLink.positions[1], rtLink.positions[2]};
            float hi[3]{lo[0], lo[1], lo[2]};
            for (std::uint32_t v = 1; v < vertexCount; ++v) {
                for (unsigned a = 0; a < 3; ++a) {
                    lo[a] = std::min(lo[a], rtLink.positions[v * 3 + a]);
                    hi[a] = std::max(hi[a], rtLink.positions[v * 3 + a]);
                }
            }
            UniversalRtScene::GeomBounds gb{};
            for (unsigned a = 0; a < 3; ++a) {
                gb.center[a] = 0.5f * (lo[a] + hi[a]);
                gb.extent[a] = 0.5f * (hi[a] - lo[a]);
            }
            rtUniversal.geometryBounds.emplace(baseKey, gb);
        }

        RenderScene::Geometry g{};
        g.Id = key;
        g.Vertices = vertexCount;
        g.Indices = indexCount;
        g.Flags = 0u;
        g.Reserved = 0u;
        RenderScene::MeshView mv{};
        mv.positions = RenderScene::Raw(rtLink.positions);
        mv.indices = RenderScene::Raw(rtLink.indices);
        // ExtractUvs returns per-triangle-corner UVs (indexCount * 2 floats); scatter to per-vertex half2
        if ((instance.hasUv || instance.alphaTexture) &&
            rt_scene::ExtractUvs(store, instance, rtLink.uvs) &&
            rtLink.uvs.size() == std::size_t(indexCount) * 2u) {
            rtUniversal.packedUvs.assign(vertexCount, 0u);
            for (std::uint32_t i = 0; i < indexCount; ++i) {
                const std::uint32_t v = rtLink.indices[i];
                if (v < vertexCount) {
                    rtUniversal.packedUvs[v] = RenderScene::PackHalfUV(rtLink.uvs[i * 2u]) |
                        (RenderScene::PackHalfUV(rtLink.uvs[i * 2u + 1u]) << 16u);
                }
            }
            g.Flags = RenderScene::GeometryFlags::HasUvs |
                (mat.cutout ? RenderScene::GeometryFlags::Cutout : 0u) |
                (emitterGeometry ? RenderScene::GeometryFlags::Emissive : 0u);
            mv.uv = RenderScene::Raw(rtUniversal.packedUvs);
        } else {
            mat.diffuseSlot = mat.panelSlot = 0u;
            mat.cutout = false;
            mat.emissive = false;
        }
        if (!RenderScene::AppendGeometry(packet, geomCursor, g, mv)) return false;
        if (knownGeometry) ++rtUniversal.returnedMeshes;
        ++newMeshes;
        return true;
    };

    const auto pushInstance = [&](const rt_scene::Instance& instance, std::uint64_t key,
                                  std::uint32_t flags, const ResolvedMat& mat, bool identityWorld, bool cameraHidden) {
        if (instCount >= RenderScene::MaxInstances) return;
        auto& dst = packet.Instances[instCount++];
        dst = {};
        dst.Id = key;
        meshes[key].lastSerial = serial;
        // Transform_helper = R * ObjectToWorld_fear, where R = 0.01 * RotX(+90 deg)
        if (identityWorld) {
            dst.Transform[0][0] =  0.01f;
            dst.Transform[1][2] = -0.01f;
            dst.Transform[2][1] =  0.01f;
        } else {
            for (unsigned c = 0; c < 4; ++c) {
                dst.Transform[0][c] =  0.01f * instance.objectToWorld[0][c];
                dst.Transform[1][c] = -0.01f * instance.objectToWorld[2][c];
                dst.Transform[2][c] =  0.01f * instance.objectToWorld[1][c];
            }
        }
        dst.Flags = flags |
            (mat.cutout ? RenderScene::InstanceFlags::CutoutGrid : 0u) |
            (mat.emissive ? RenderScene::InstanceFlags::Emissive : 0u);
        dst.AlbedoRgb8 = mat.ambientRgb8;
        dst.DiffuseTextureSlot = mat.diffuseSlot;
        dst.Surface = mat.cutout ? 0u : RenderScene::SurfaceFlags::Opaque;
        if (mat.cutout) considerCutout(instance, identityWorld);
        if (cameraHidden) dst.SetCameraVisible(false);
        if (mat.panelSlot && instCount >= RenderScene::MaxInstances) return;
        if (mat.emissive || mat.panelSlot) {
            // Share the BLAS. The emitter-only instance contributes light
            // without replacing the opaque material or casting a second shadow.
            auto& emitter = mat.panelSlot ? packet.Instances[instCount++] : dst;
            if (mat.panelSlot) {
                emitter = dst;
                emitter.Flags |= RenderScene::InstanceFlags::Emissive | RenderScene::InstanceFlags::EmissiveOnly;
                emitter.DiffuseTextureSlot = mat.panelSlot;
                ++litPanels;
            }
            std::memcpy(&emitter.Reserved, &mat.emissiveStrength, sizeof(mat.emissiveStrength));
            // Bit 15 (0x8000): additive/bright emissive ceiling (8.0 instead of 1.5);
            // Bit 14 (0x4000): ignore texture alpha in EmitterAlpha so X8R8G8B8/0-alpha glow maps still emit.
            emitter.MaterialSlots = 0xc000u;
            hasAnyEmissive = true;
        }
    };

    const auto originOf = [](const rt_scene::Instance& inst) {
        return std::array<float, 3>{inst.objectToWorld[0][3], inst.objectToWorld[1][3], inst.objectToWorld[2][3]};
    };
    const auto distSq = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        float s = 0.0f;
        for (unsigned i = 0; i < 3; ++i) s += (a[i] - b[i]) * (a[i] - b[i]);
        return s;
    };

    // Gather static level, rigid props, and skinned characters from the last frame
    constexpr float SkinnedRadius = 1500.0f, NearEyeVertex = 30.0f;
    const std::uint64_t payload = ++rtLink.skinPayload;
    std::vector<std::pair<const rt_scene::Instance*, std::uint64_t>> moving;
    std::vector<std::pair<std::size_t, std::uint32_t>> placedBodies;
    for (const auto& instance : rtGather.frame.Last()) {
        if (!instance.hasWorld) continue;
        const auto key = rt_scene::GeometryKey(instance);
        if (instance.skinned) {
            if (!rtCharacters) continue;
            double distance = 0.0;
            for (unsigned axis = 0; axis < 3; ++axis) {
                const double off = instance.objectToWorld[axis][3] - eyeFear[axis];
                distance += off * off;
            }
            if (distance > double(SkinnedRadius) * SkinnedRadius) continue;
            const auto* bones = rtGather.frame.LastBones(instance);
            if (!bones) continue;
            auto& bodies = rtLink.bodies;
            std::ptrdiff_t match = -1;
            float best = 64.0f * 64.0f;
            for (std::size_t b = 0; b < bodies.size(); ++b) {
                if (bodies[b].key != key || bodies[b].lastFrame == payload) continue;
                const float d = distSq(originOf(bodies[b].instance), originOf(instance));
                if (d < best) { best = d; match = std::ptrdiff_t(b); }
            }
            if (match < 0) {
                if (bodies.size() >= 256) continue;
                RtLink::Body fresh;
                fresh.key = key;
                fresh.dynamicKey = 0x8000000000000000ull | (++rtUniversal.nextSkinPoseId);
                bodies.push_back(fresh);
                match = std::ptrdiff_t(bodies.size() - 1);
            }
            auto& body = bodies[std::size_t(match)];
            if (rtUniversal.invalidMeshes.contains(body.dynamicKey)) {
                body.lastFrame = payload;
                continue;
            }
            if (!meshes.contains(body.dynamicKey)) body.lastPose = 0;
            const std::size_t boneValues = std::size_t(instance.boneRegisters) * 4;
            bool same = body.bones.size() == boneValues;
            for (std::size_t v = 0; v < boneValues && same; ++v)
                same = std::abs(bones[v / 4][v % 4] - body.bones[v]) <= 1e-4f;
            body.still = same ? body.still + 1 : 0;
            body.bones.resize(boneValues);
            for (std::size_t v = 0; v < boneValues; ++v) body.bones[v] = bones[v / 4][v % 4];
            body.instance = instance;
            body.lastFrame = payload;
            body.missed = 0;
            const bool needPose = !body.lastPose || (!same && (payload - body.lastPose >= 6));
            if (needPose && newMeshes < RenderScene::MaxNewMeshes) {
                auto& mesh = rtLink.skinMeshes[key].mesh;
                if (!mesh.valid && !mesh.indices.empty()) continue;
                if (!mesh.valid && !rt_scene::BuildSkinnedMesh(store, instance, mesh)) {
                    mesh.indices.assign(1, 0);
                    continue;
                }
                if (!rt_scene::PoseSkinned(mesh, bones, instance.boneRegisters, rtLink.positions)) continue;
                body.eyeAnchor = false;
                const auto& m = instance.objectToWorld;
                for (std::size_t v = 0; v + 2 < rtLink.positions.size() && !body.eyeAnchor; v += 3) {
                    const float* q = &rtLink.positions[v];
                    double d = 0.0;
                    for (unsigned r = 0; r < 3; ++r) {
                        const double w = m[r][0] * q[0] + m[r][1] * q[1] + m[r][2] * q[2] + m[r][3] - eyeFear[r];
                        d += w * w;
                    }
                    body.eyeAnchor = d < double(NearEyeVertex) * NearEyeVertex;
                }
                const auto vertexCount = static_cast<std::uint32_t>(rtLink.positions.size() / 3);
                const auto indexCount = static_cast<std::uint32_t>(mesh.indices.size());
                if (vertexCount && indexCount && (indexCount % 3) == 0) {
                    const std::uint64_t poseId = 0x8000000000000000ull | (++rtUniversal.nextSkinPoseId);
                    RenderScene::Geometry g{poseId, vertexCount, indexCount, 0u, 0u};
                    RenderScene::MeshView mv{};
                    mv.positions = RenderScene::Raw(rtLink.positions);
                    mv.indices = RenderScene::Raw(mesh.indices);
                    if (RenderScene::AppendGeometry(packet, geomCursor, g, mv)) {
                        body.dynamicKey = poseId;
                        body.lastPose = payload;
                        ++newMeshes;
                    }
                }
            }
            if (body.lastPose) {
                const std::uint32_t idx = instCount;
                ResolvedMat skinMat{};
                if (const auto* range = RtMaterialFor(body.instance)) {
                    if (range->material.diffuse) skinMat.diffuseSlot = ensureColorSlot(range->material.diffuse);
                    if (range->material.ambient) skinMat.ambientRgb8 = range->material.ambient & 0x00ffffffu;
                }
                pushInstance(body.instance, body.dynamicKey, RenderScene::InstanceFlags::DynamicSkinned, skinMat, false, false);
                if (instCount > idx) placedBodies.emplace_back(std::size_t(match), idx);
            }
            continue;
        }
        if (rt_scene::PlacedAsIs(instance)) rtLink.level.try_emplace(key, instance);
        else moving.emplace_back(&instance, key);
    }

    // Mark player's own body as camera-hidden so it appears in reflections/mirrors without self-shadowing
    std::vector<std::array<float, 3>> ownOrigins;
    for (const auto& [bodyIdx, instIdx] : placedBodies) {
        (void)instIdx;
        const auto& body = rtLink.bodies[bodyIdx];
        const auto at = originOf(body.instance);
        const double x = at[0] - eyeFear[0], z = at[2] - eyeFear[2];
        const bool stillUnderEye = body.own && x * x + z * z <= 48.0 * 48.0 && std::abs(at[1] - eyeFear[1]) <= 200.0;
        if (body.eyeAnchor || stillUnderEye) ownOrigins.push_back(at);
    }
    for (const auto& [bodyIdx, instIdx] : placedBodies) {
        auto& body = rtLink.bodies[bodyIdx];
        const auto at = originOf(body.instance);
        body.own = std::any_of(ownOrigins.begin(), ownOrigins.end(), [&](const auto& o) { return distSq(o, at) < 16.0f; });
        if (body.own) packet.Instances[instIdx].SetCameraVisible(false);
    }
    std::erase_if(rtLink.bodies, [&](const auto& body) {
        return body.lastFrame != payload && (body.own || payload - body.lastFrame > 10);
    });

    // Persistent rigid props (grates, buckets, crates, swinging lamps)
    constexpr std::uint64_t PropFollowFrames = 5, PropSettleFrames = 60;
    auto& props = rtLink.props;
    const auto propFrame = ++rtLink.propFrame;
    std::vector<std::ptrdiff_t> propOf(moving.size(), -1);
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (std::size_t m = 0; m < moving.size(); ++m) {
            if (propOf[m] >= 0) continue;
            const auto& [instPtr, key] = moving[m];
            const auto at = originOf(*instPtr);
            float best = pass == 0 ? 1.0f : 128.0f * 128.0f;
            for (std::size_t p = 0; p < props.size(); ++p) {
                if (props[p].key != key || props[p].lastFrame == propFrame ||
                    (pass == 1 && props[p].lastFrame + PropFollowFrames < propFrame)) continue;
                const float d = distSq(originOf(props[p].instance), at);
                if (d <= best) { best = d; propOf[m] = std::ptrdiff_t(p); }
            }
            if (propOf[m] >= 0) props[std::size_t(propOf[m])].lastFrame = propFrame;
        }
    }
    const std::array<float, 3> eyeF{float(eyeFear[0]), float(eyeFear[1]), float(eyeFear[2])};
    for (std::size_t m = 0; m < moving.size(); ++m) {
        const auto& [instPtr, key] = moving[m];
        const auto at = originOf(*instPtr);
        const bool nearEye = distSq(at, eyeF) < 100.0f * 100.0f;
        if (propOf[m] < 0) {
            if (props.size() < 4096) props.push_back({*instPtr, key, propFrame, 0, 0, nearEye, eyeF, at});
            continue;
        }
        auto& prop = props[std::size_t(propOf[m])];
        // A stationary panel stays in the TLAS when the player walks up to its pivot.
        // For a prop first seen up close, camera travel without matching prop motion
        // rules out an attachment. Reconsider it when its placement changes.
        if (distSq(prop.originAtRest, at) > 1.0f) {
            prop.movedFrame = propFrame;
            prop.eyeAtRest = eyeF;
            prop.originAtRest = at;
            prop.nearEye = nearEye;
        } else if (!nearEye || distSq(prop.eyeAtRest, eyeF) > 8.0f * 8.0f) {
            prop.nearEye = false;
        }
        prop.instance = *instPtr;
        prop.missed = 0;
    }
    std::erase_if(props, [&](auto& prop) {
        if (prop.lastFrame == propFrame) return false;
        if (prop.nearEye) return true;
        // Drop any prop that has moved once it stops being drawn so first-person weapons or carried/moving
        // objects never leave frozen 600-frame ghost copies floating in reflections.
        if (prop.movedFrame && propFrame - prop.lastFrame > PropFollowFrames)
            return true;
        return propFrame - prop.lastFrame > 600;
    });

    for (const auto& [sourceKey, instance] : rtLink.level) {
        auto exact = instance;
        std::memset(exact.objectToWorld, 0, sizeof(exact.objectToWorld));
        exact.objectToWorld[0][0] = exact.objectToWorld[1][1] = exact.objectToWorld[2][2] = 1.0f;
        RtUseAmbientCutout(exact);
        auto key = rt_scene::GeometryKey(exact);
        if (key != sourceKey && rtLink.level.contains(key)) continue;
        ResolvedMat mat{};
        if (!ensureGeometry(exact, key, mat, true)) continue;
        pushInstance(exact, key, RenderScene::InstanceFlags::StaticArchitecture, mat, true, false);
    }
    for (const auto& prop : props) {
        auto inst = prop.instance;
        RtUseAmbientCutout(inst);
        // A fence pivot can be within a metre of the eye on its first draw.
        // Keep its mask even while other possible attachments are withheld.
        if (prop.nearEye && !inst.alphaTexture) continue;
        auto key = rt_scene::GeometryKey(inst);
        ResolvedMat mat{};
        if (!ensureGeometry(inst, key, mat, false)) continue;
        const bool movingProp = prop.movedFrame != 0 && propFrame - prop.movedFrame < PropSettleFrames;
        const std::uint32_t propFlag = movingProp ? RenderScene::InstanceFlags::DynamicRigid
                                                  : RenderScene::InstanceFlags::StaticProp;
        pushInstance(inst, key, propFlag, mat, false, false);
    }

    // Populate remaining FrameData fields
    for (unsigned r = 0; r < 4; ++r) {
        for (unsigned c = 0; c < 4; ++c) {
            frame.WorldToClip[r][c] = static_cast<float>(worldToClipHelper[r][c]);
            frame.ClipToRelativeWorld[r][c] = static_cast<float>(clipToRelWorld[r][c]);
            frame.RelativeWorldToPreviousClip[r][c] = static_cast<float>(relWorldToPrevClip[r][c]);
        }
    }
    for (unsigned i = 0; i < 3; ++i) frame.EyePosition[i] = static_cast<float>(eyeHelper[i]);
    const float currentJitter[2] = {live.jitterPixels[0], live.jitterPixels[1]};
    RayTracingSceneProtocol::SetRasterOffsets(frame, currentJitter, historyValid ? rtUniversal.prevJitter : currentJitter);
    // Cutout thresholds for alpha-tested grates/fences (FractionScale stays 0 for plain RGB UNORM normals)
    frame.Materials.CutoutDefault = 0.5f;
    frame.Materials.StrandMinified = 0.25f;
    frame.Materials.CutoutJitter = 0.0f;
    for (unsigned i = 0; i < 4; ++i) frame.Materials.CutoutReference[i] = 0.5f;

    frame.SunDirection[0] = 0.0f;
    frame.SunDirection[1] = 0.3f;
    frame.SunDirection[2] = 0.953939f;
    frame.SunIntensity = 0.0f;
    frame.SunColor[0] = frame.SunColor[1] = frame.SunColor[2] = 1.0f;
    const float ambientLevel = float(live_server::dxrAmbientMilli.load(std::memory_order_relaxed)) / 1000.0f;
    frame.AmbientScale = 1.0f;
    frame.AmbientColor[0] = ambientLevel;
    frame.AmbientColor[1] = ambientLevel;
    frame.AmbientColor[2] = ambientLevel;
    frame.SkyZenithColor[0] = 0.02f;
    frame.SkyZenithColor[1] = 0.03f;
    frame.SkyZenithColor[2] = 0.05f;
    frame.SkyHorizonColor[0] = 0.04f;
    frame.SkyHorizonColor[1] = 0.05f;
    frame.SkyHorizonColor[2] = 0.07f;
    frame.MaxRayDistance = 80.0f;
    frame.FullRoughness = float(live_server::dxrFullRoughnessMilli.load(std::memory_order_relaxed)) / 1000.0f;
    frame.GlossCutoff = 0.05f;
    frame.Wetness = 0.0f;
    frame.NearClip = std::max(0.01f, static_cast<float>(camera.nearPlane * 0.01));
    frame.FarClip = std::max(frame.NearClip + 1.0f, static_cast<float>((camera.farPlane > 0 ? camera.farPlane : 10000.0) * 0.01));
    frame.FrameIndex = ++rtUniversal.frameIndex;
    frame.BlasBudgetMiB = 512u;
    frame.SceneEpoch = rtUniversal.epoch;
    frame.NightEmission = 1.0f;
    frame.TargetMs = 10.0f;
    frame.InteriorFactor = 1.0f;
    // DisableLampRadius (bit 3) + DisableSsrCoverage (bit 8): crisp point-lamp shadows for thin grates,
    // and skip the helper's coarse 8-step StaticScreenContact so foreground walls/weapons never bleed into DXR reflections.
    frame.Fx.Paint.DisabledQuality = 8u | 256u;

    namespace F = RenderScene::ReflectionFlags;
    std::uint32_t rtFlags = F::Enabled | F::Filter | F::Adaptive | F::Budget;
    if (historyValid) rtFlags |= F::HistoryValid;
    if (hasDiffuseGuide) rtFlags |= F::HasDiffuse;
    if (rtReflections && hasReflectionTarget) rtFlags |= F::Reflections;
    if (rtBounce) {
        rtFlags |= F::DiffuseGI;
        if (live_server::dxrNrdEnabled.load(std::memory_order_relaxed)) rtFlags |= F::NrdDiffuse;
    }
    if (rtAmbientOcclusion) rtFlags |= F::AmbientOcclusion;
    if (rtLampShadows) {
        rtFlags |= F::LocalShadows;
        // Reservoirs alone also schedule the helper's local shadow pass.
        if (live_server::dxrReservoirsEnabled.load(std::memory_order_relaxed)) rtFlags |= F::Reservoirs;
    }
    if (live_server::dxrProbesEnabled.load(std::memory_order_relaxed)) rtFlags |= F::Probes;
    if (hasAnyEmissive) rtFlags |= F::HasEmissive | F::Emissive;
    frame.Flags = rtFlags;

    // Convert F.E.A.R. particles to RenderScene::Effects::Particle (up to 64 nearest sprites)
    if (!rtFrameParticles.empty()) {
        const std::size_t pCount = std::min<std::size_t>(rtFrameParticles.size(), 64u);
        const auto pPriority = [&](const rt_link::Particle& p) {
            double d2 = 0.0;
            for (unsigned i = 0; i < 3; ++i) {
                const double o = p.position[i] - eyeFear[i];
                d2 += o * o;
            }
            return double(p.radius) * std::abs(double(p.alpha)) / (2500.0 + d2);
        };
        std::partial_sort(rtFrameParticles.begin(), rtFrameParticles.begin() + pCount, rtFrameParticles.end(),
            [&](const auto& a, const auto& b) { return pPriority(a) > pPriority(b); });
        for (std::size_t i = 0; i < pCount; ++i) {
            const auto& src = rtFrameParticles[i];
            auto& dst = frame.Fx.Particle[i];
            dst.Position[0] =  0.01f * src.position[0];
            dst.Position[1] = -0.01f * src.position[2];
            dst.Position[2] =  0.01f * src.position[1];
            dst.Radius = std::max(0.01f, src.radius * 0.01f);
            dst.Color[0] = std::max(0.0f, src.color[0]);
            dst.Color[1] = std::max(0.0f, src.color[1]);
            dst.Color[2] = std::max(0.0f, src.color[2]);
            dst.Opacity = src.alpha;
        }
        frame.Fx.Particles = static_cast<std::uint32_t>(pCount);
    }

    // Convert F.E.A.R. level lights to RenderScene::Light (Z-up, meters)
    std::uint32_t lightCount = 0, fillCount = 0;
    const float lightScale = float(live_server::dxrLightScaleMilli.load(std::memory_order_relaxed)) / 1000.0f;
    for (std::size_t i = 0; i < candidates.size() && i < housingRadius.size(); ++i) {
        const auto& src = candidates[i];
        if (!(src.inverseRadius > 0.0f)) continue;
        auto& dst = frame.Lights[lightCount++];
        dst = {};
        dst.Position[0] =  0.01f * src.position[0];
        dst.Position[1] = -0.01f * src.position[2];
        dst.Position[2] =  0.01f * src.position[1];
        dst.InverseRadius = src.inverseRadius * 100.0f;
        dst.Color[0] = std::max(0.0f, src.color[0]) * lightScale;
        dst.Color[1] = std::max(0.0f, src.color[1]) * lightScale;
        dst.Color[2] = std::max(0.0f, src.color[2]) * lightScale;
        if (src.flags & rt_link::LightFill) {
            // FEAR's PointFill uses a wrapped diffuse lobe without visibility
            // rays. Preserve its full radius and keep it out of shadow ranking
            // on both reflected hits and the primary surface.
            dst.Flags = RenderScene::LightFlags::Fill | RenderScene::LightFlags::WrappedFill;
            ++fillCount;
            continue;
        }
        dst.Flags = RenderScene::LightFlags::FixedSource | RenderScene::LightFlags::OccludeFill;
        dst.Pad[0] = housingRadius[i];
        // Emergency selects the helper's per-pixel FlashShadow resolve. It
        // excludes this lamp from the filtered pass, avoiding double shadows.
        if (&src == cutoutLamp) dst.Flags |= RenderScene::LightFlags::Emergency;
        if (src.type == rt_link::Spot) {
            // Derive spot axis from row 2 of spot projection (forward direction in F.E.A.R. world space)
            const float dx = src.projection[2][0], dy = src.projection[2][1], dz = src.projection[2][2];
            const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (len > 1e-4f) {
                dst.Direction[0] =  dx / len;
                dst.Direction[1] = -dz / len;
                dst.Direction[2] =  dy / len;
                dst.OuterCos = 0.5f;
                dst.InnerCos = 0.85f;
                dst.Flags |= RenderScene::LightFlags::Spot;
            }
        }
    }
    frame.LightCount = lightCount;
    rtUniversal.cutoutLampSlot = cutoutLamp ? cutoutLamp->slot : 0u;

    packet.GeometryBytes = static_cast<std::uint32_t>(geomCursor);
    packet.InstanceCount = instCount;
    packet.DynamicCount = 0;
    packet.MotionOnly = 0;
    MemoryBarrier();
    packet.FrameSerial = frame.FrameIndex;
    rtUniversal.serial = serial;
    packet.Serial = serial;

    rtUniversal.prevWorldToClipHelper = worldToClipHelper;
    rtUniversal.hasPrevWorldToClip = true;
    rtUniversal.prevJitter[0] = currentJitter[0];
    rtUniversal.prevJitter[1] = currentJitter[1];
    if (frame.FrameIndex - rtUniversal.lastLoggedFrame >= 300) {
        rtUniversal.lastLoggedFrame = frame.FrameIndex;
        // BuiltInstances is the reply to the preceding Evaluate.
        Log("status stage=dxr-universal frame=%u epoch=%u result=%u instances=%u built=%u resident=%u lights=%u new_meshes=%u dxr_us=%u flags=0x%08X "
            "resubmitted=%u unconfirmed=%u texture_slots=%zu black_diffuse=%u missing_diffuse=%u lit_panels=%u "
            "cutouts=%u shadow_eligible=%zu cutout_lamp=%u fill_lights=%u",
            frame.FrameIndex, rtUniversal.epoch, static_cast<unsigned>(packet.Result), rtUniversal.lastInstances,
            packet.BuiltInstances, packet.ResidentMeshes, rtUniversal.lastLights, rtUniversal.lastNewMeshes, packet.DxrGpuUs, rtFlags,
            rtUniversal.returnedMeshes, rtUniversal.unconfirmedMeshes, rtUniversal.textureSlots.size(),
            blackDiffuse, missingDiffuse, litPanels, cutouts, shadowEligible, rtUniversal.cutoutLampSlot, fillCount);
        if (cutoutLamp)
            Log("status stage=dxr-cutout-shadow slot=%u world=%.1f,%.1f,%.1f radius=%.1f housing_m=%.2f",
                cutoutLamp->slot, cutoutLamp->position[0], cutoutLamp->position[1], cutoutLamp->position[2],
                1.0f / cutoutLamp->inverseRadius, housingRadius[cutoutLamp - candidates.data()]);
        rtUniversal.returnedMeshes = rtUniversal.unconfirmedMeshes = 0;
    }
    rtUniversal.lastInstances = instCount;
    rtUniversal.lastLights = lightCount;
    rtUniversal.lastNewMeshes = newMeshes;
}
