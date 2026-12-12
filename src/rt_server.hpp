#pragma once

// The helper's ray-traced scene (see rt_link.hpp): a bottom-level acceleration structure for each geometry the game
// sends, built once, and a top-level one over the frame's instances, built on every payload. Its own command lists on
// the helper's queue, ahead of the FSR work of the same Evaluate; nothing waits for the GPU but a slot reused after
// three payloads or an epoch change. Trace and Show record into the FSR helper's own list of the same Evaluate.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "rt_link.hpp"
#include "rt_trace.h"

namespace rt_server {

using Microsoft::WRL::ComPtr;
using LogFunction = void (*)(const char* format, ...);

class Scene {
public:
    // False when this GPU or driver has no DXR 1.1; why says so
    bool Init(ID3D12Device* device, ID3D12CommandQueue* queue, LogFunction log, char* why, std::size_t whySize)
    {
        log_ = log;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(device_.GetAddressOf())))) {
            std::snprintf(why, whySize, "no ID3D12Device5 (update Windows and the GPU driver)");
            return false;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
        if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
            options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
            std::snprintf(why, whySize, "no DXR 1.1 on this GPU or driver (tier %d)", int(options.RaytracingTier));
            device_.Reset();
            return false;
        }
        queue_ = queue;
        for (auto& allocator : allocators_)
            Check(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
                "CreateCommandAllocator");
        Check(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr,
            IID_PPV_ARGS(list_.GetAddressOf())), "CreateCommandList");
        Check(list_->Close(), "Close command list");
        Check(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf())), "CreateFence");
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_) throw std::runtime_error("CreateEvent failed");

        // The top level is sized once for the most instances a payload may hold
        for (auto& instances : instances_) {
            instances = Buffer(D3D12_HEAP_TYPE_UPLOAD, rt_link::MaxInstances * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
                D3D12_RESOURCE_STATE_GENERIC_READ, false);
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs = UINT(rt_link::MaxInstances);
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
        device_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
        tlas_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ResultDataMaxSizeInBytes,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true);
        tlas_->SetName(L"Ray tracing top level");
        tlasScratch_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
        CreateTracing();
        log_("Ray tracing: DXR 1.1, top level %.1f MB for %zu instances", double(prebuild.ResultDataMaxSizeInBytes) / 1048576.0,
            rt_link::MaxInstances);
        return true;
    }

    // Ambient occlusion and, with bounce, the light bounced in, from the decoded depth (R32 device z) and the scene
    // (RGBA8, both at the render size in a shader-readable state), at half that size, denoised over the frames
    // (rt_trace.hlsl)
    struct TraceSettings {
        std::uint64_t frame = 0; // the diffuse and reflection passes of one displayed frame share this index
        float reach = 150.0f;   // game units: 1.5 m
        float bias = 1.0f;
        std::uint32_t rays = 8;
        std::uint32_t view = 1;   // 3: the alignment check instead of occlusion, 4: the bounce shown
        bool bounce = false;
        bool occlusion = true;
        bool reflection = false;
        bool reflectionNormalsSrgb = false;
        bool lampLight = false;
        bool nativeColor = false;
        float bounceReach = 400.0f;
        std::uint32_t bounceRays = 4;
        float jitterX = 0, jitterY = 0; // the frame's shift in render pixels, x right and y down
        bool historyValid = false;      // false after a camera cut
        float worldToClip[4][4]{};
        float previousWorldToClip[4][4]{};
        float previousEye[3]{};
        float previousJitter[2]{};
        std::uint32_t lightCount = 0;
        std::uint32_t shadowLightCount = 0;
        rt_link::Light lights[rt_link::MaxLights]{};
        float reflectionFullRoughness = 0.6f; // the game's [Lighting] ScreenReflectionsFullRes
        float emissiveBoost = 4.0f;           // the game's [RayTracing] BounceEmissive
        float ambientScale = 3.14159265f;     // the game's [RayTracing] AmbientScale
        unsigned quality = 2, effects = 0, budgetMs = 10;
        float sky[4]{};
        bool fastReflections = false;         // the game's [RayTracing] FastReflections
        std::uint32_t skip = 0;               // live rt-skip: trace parts left out (rt_trace.hlsl Skip*)
    };

    // gameOcclusion and gameBounce, if given, also get the results with their view depth (fsr_link::Occlusion and
    // Bounce), in the unordered-access state
    bool Trace(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, ID3D12Resource* color, const float clipToWorld[4][4],
        std::uint32_t width, std::uint32_t height, const TraceSettings& settings, ID3D12Resource* gameOcclusion = nullptr,
        ID3D12Resource* gameBounce = nullptr, ID3D12Resource* gameReflection = nullptr, ID3D12Resource* gameShadows = nullptr,
        ID3D12Resource* reflectionNormals = nullptr, ID3D12Resource* nativeColor = nullptr,
        ID3D12Resource* reflectionSpecular = nullptr, ID3D12Resource* reflectionSource = nullptr,
        ID3D12Resource* ambientColor = nullptr)
    {
        if (!built_ || !depth || !color || !width || !height) return false;
        // The occlusion and the bounce at half the render size; the reflections at the render size, where a smooth
        // receiver traces its own ray and a rough one only at its 2x2 block's anchor (rt_trace.hlsl FillReflection). At
        // half size for all, the reflection DXR fills in for SSR was blockier and softer than SSR's, which is full size
        // on smooth receivers. The two grids need calls of their own: the frame's main call carries the occlusion or
        // the bounce only for a view of them before the diffuse call had one, and then traces them first on their own
        if (settings.reflection && (settings.occlusion || settings.bounce || (settings.view >= 1 && settings.view <= 4))) {
            auto diffuse = settings;
            diffuse.reflection = false;
            diffuse.effects &= ~16u;
            const bool traced = Trace(list, depth, color, clipToWorld, width, height, diffuse, gameOcclusion, gameBounce,
                nullptr, gameShadows, reflectionNormals, nativeColor, nullptr, nullptr, ambientColor);
            auto reflection = settings;
            reflection.occlusion = false;
            reflection.bounce = false;
            reflection.view = 0;
            return Trace(list, depth, color, clipToWorld, width, height, reflection, nullptr, nullptr, gameReflection, nullptr,
                reflectionNormals, nativeColor, reflectionSpecular, reflectionSource) && traced;
        }
        const std::uint32_t halfWidth = (width + 1) / 2, halfHeight = (height + 1) / 2;
        const std::uint32_t traceWidth = settings.reflection ? width : halfWidth, traceHeight = settings.reflection ? height : halfHeight;
        bool fresh = false;
        if (!reflectionRaw_ || width != reflectionWidth_ || height != reflectionHeight_) {
            constexpr auto half4 = DXGI_FORMAT_R16G16B16A16_FLOAT;
            reflectionRaw_ = Texture(width, height, half4);
            reflectionGuide_ = Texture(width, height, half4);
            reflectionMotion_ = Texture(width, height, half4);
            fog_ = Texture((width + 3) / 4, (height + 3) / 4, half4);
            WriteView(reflectionMotion_.Get(), half4, ReflectionMotion);
            WriteView(fog_.Get(), half4, FogWrite);
            for (unsigned i = 0; i < 2; ++i) {
                reflectionHistory_[i] = Texture(width, height, half4);
                reflectionGeometry_[i] = Texture(width, height, half4);
                WriteView(reflectionHistory_[i].Get(), half4, Descriptor(ReflectionHistoryA + i));
                WriteView(reflectionGeometry_[i].Get(), half4, Descriptor(ReflectionGeometryA + i));
            }
            WriteView(reflectionRaw_.Get(), half4, ReflectionRaw);
            WriteView(reflectionGuide_.Get(), half4, ReflectionGuide);
            reflectionWidth_ = width;
            reflectionHeight_ = height;
            lastReflectionFrame_ = 0; // no history at the new size
        }
        if (!occlusion_ || halfWidth != traceWidth_ || halfHeight != traceHeight_) {
            constexpr auto half4 = DXGI_FORMAT_R16G16B16A16_FLOAT;
            occlusion_ = Texture(halfWidth, halfHeight, DXGI_FORMAT_R16_FLOAT);
            raw_ = Texture(halfWidth, halfHeight, DXGI_FORMAT_R16_FLOAT);
            history_[0] = Texture(halfWidth, halfHeight, half4);
            history_[1] = Texture(halfWidth, halfHeight, half4);
            bounceRaw_ = Texture(halfWidth, halfHeight, half4);
            bounce_[0] = Texture(halfWidth, halfHeight, half4);
            bounce_[1] = Texture(halfWidth, halfHeight, half4);
            WriteView(occlusion_.Get(), DXGI_FORMAT_R16_FLOAT, OcclusionWrite);
            WriteView(raw_.Get(), DXGI_FORMAT_R16_FLOAT, RawWrite);
            WriteView(history_[0].Get(), half4, HistoryA);
            WriteView(history_[1].Get(), half4, HistoryB);
            WriteView(bounceRaw_.Get(), half4, BounceRaw);
            WriteView(bounce_[0].Get(), half4, BounceA);
            WriteView(bounce_[1].Get(), half4, BounceB);
            traceWidth_ = halfWidth;
            traceHeight_ = halfHeight;
            fresh = true;
        }
        if (gameOcclusion && gameOcclusion != gameView_) {
            WriteView(gameOcclusion, DXGI_FORMAT_R16G16B16A16_FLOAT, GameOcclusion);
            gameView_ = gameOcclusion;
        }
        if (gameBounce && gameBounce != gameBounceView_) {
            WriteView(gameBounce, DXGI_FORMAT_R16G16B16A16_FLOAT, GameBounce);
            gameBounceView_ = gameBounce;
        }
        if (gameReflection && gameReflection != gameReflectionView_) {
            WriteView(gameReflection, DXGI_FORMAT_R16G16B16A16_FLOAT, GameReflection);
            gameReflectionView_ = gameReflection;
        }
        if (gameShadows && gameShadows != gameShadowsView_) {
            WriteView(gameShadows, DXGI_FORMAT_R16G16B16A16_FLOAT, GameShadows);
            gameShadowsView_ = gameShadows;
        }
        if (reflectionNormals && reflectionNormals != reflectionNormalsView_) {
            ReadView(reflectionNormals, DXGI_FORMAT_R8G8B8A8_UNORM, ReflectionNormalRead);
            reflectionNormalsView_ = reflectionNormals;
        }
        if (reflectionSpecular && reflectionSpecular != reflectionSpecularView_) {
            ReadView(reflectionSpecular, DXGI_FORMAT_R8G8B8A8_UNORM, ReflectionSpecularRead);
            reflectionSpecularView_ = reflectionSpecular;
        }
        if (depth != depthView_) {
            ReadView(depth, DXGI_FORMAT_R32_FLOAT, DepthRead);
            depthView_ = depth;
        }
        if (color != colorView_) {
            ReadView(color, DXGI_FORMAT_R8G8B8A8_UNORM, ColorRead);
            colorView_ = color;
        }
        const bool reflectionSourceChanged = settings.reflection && (bool(reflectionSource) != hadReflectionSource_);
        if (settings.reflection) hadReflectionSource_ = reflectionSource != nullptr;
        if (reflectionSource && reflectionSource != reflectionSourceView_) {
            ReadView(reflectionSource, DXGI_FORMAT_R8G8B8A8_UNORM, ReflectionSourceRead);
            reflectionSourceView_ = reflectionSource;
        }
        if (nativeColor != nativeColorView_) {
            ReadView(nativeColor, DXGI_FORMAT_R8G8B8A8_UNORM, NativeColorRead);
            nativeColorView_ = nativeColor;
        }
        if (ambientColor && ambientColor != ambientColorView_) {
            ReadView(ambientColor, DXGI_FORMAT_R8G8B8A8_UNORM, AmbientColorRead);
            ambientColorView_ = ambientColor;
        }
        const bool useNativeColor = settings.nativeColor && nativeColor;
        // The copy before the lamps only adds a small tint at props, and a frame without a lamp pass has none: its
        // coming and going does not restart the bounce's history
        const bool diffuseColorChanged = useNativeColor != diffuseNativeColor_;
        const bool reflectionColorChanged = useNativeColor != reflectionNativeColor_;
        if (settings.bounce || settings.occlusion) diffuseNativeColor_ = useNativeColor;
        if (settings.reflection) reflectionNativeColor_ = useNativeColor;
        // The bounce's history starts over when it was not kept up
        const bool bounceFresh = settings.bounce && !bounceKept_;
        if (settings.bounce || settings.occlusion) bounceKept_ = settings.bounce && settings.view != 3;

        TraceConstants constants{};
        std::memcpy(constants.clipToWorld, clipToWorld, sizeof(constants.clipToWorld));
        std::memcpy(constants.worldToClip, settings.worldToClip, sizeof(constants.worldToClip));
        std::memcpy(constants.previousWorldToClip, settings.previousWorldToClip, sizeof(constants.previousWorldToClip));
        constants.renderSize[0] = width;
        constants.renderSize[1] = height;
        constants.traceSize[0] = traceWidth;
        constants.traceSize[1] = traceHeight;
        constants.frame = static_cast<std::uint32_t>(settings.frame);
        constants.view = settings.view;
        constants.reach = settings.reach;
        constants.bias = settings.bias;
        constants.rays = settings.occlusion ? settings.rays : 0;
        // A view 3 frame writes no history: the next occlusion frame starts over
        constants.historyValid = settings.historyValid && !fresh && !bounceFresh && !diffuseColorChanged &&
            lastDiffuseFrame_ != 0 && lastDiffuseFrame_ + 1 == settings.frame && settings.view != 3;
        constants.jitter[0] = settings.jitterX;
        constants.jitter[1] = settings.jitterY;
        constants.parity = constants.frame & 1;
        constants.writeGame = (gameOcclusion ? 1u : 0u) | (gameBounce && settings.bounce ? 2u : 0u) |
            (gameReflection && settings.reflection ? 4u : 0u);
        std::memcpy(constants.previousEye, settings.previousEye, sizeof(constants.previousEye));
        constants.wantBounce = settings.bounce ? 1u : 0u;
        constants.bounceReach = settings.bounceReach;
        constants.bounceRays = settings.bounceRays;
        constants.lightCount = settings.lightCount;
        constants.shadowFaceSize = rt_link::ShadowFaceSize;
        constants.wantReflection = settings.reflection;
        constants.wantOcclusion = settings.occlusion;
        constants.wantLampLight = settings.lampLight;
        constants.reflectionNormalMode = reflectionNormals && (!settings.reflection || reflectionSpecular) ?
            (settings.reflectionNormalsSrgb ? 2 : 1) : 0;
        constants.colorInputs = (useNativeColor ? 1u : 0u) | (reflectionSource ? 2u : 0u) | (ambientColor ? 4u : 0u);
        constants.shadowLightCount = settings.shadowLightCount;
        constants.reflectionHistoryValid = settings.historyValid && lastReflectionFrame_ != 0 && lastReflectionFrame_ + 1 == settings.frame &&
            !fresh && !reflectionColorChanged && !reflectionSourceChanged;
        std::copy_n(settings.previousJitter, 2, constants.previousJitter);
        constants.emitterCount = settings.bounce ? activeEmitterCount_ : 0;
        constants.reflectionFullRoughness = settings.reflectionFullRoughness;
        constants.emissiveBoost = settings.emissiveBoost;
        constants.fastReflections = settings.fastReflections ? 1u : 0u;
        constants.effects = settings.effects;
        constants.sceneEpoch = epoch_;
        if (settings.reflection && motionSerial_ != payloadSerial_) {
            if (motionSerial_ + 1 == payloadSerial_) {
                constants.motionCount = motionCount_;
                std::memcpy(constants.motion, motion_, motionCount_ * sizeof(motion_[0]));
            }
            motionSerial_ = payloadSerial_;
        }
        std::copy_n(settings.sky, 4, constants.sky);
        const float minimum[] = {0.85f, 0.45f, 0.f, 0.f};
        budgetMs_ = float(settings.budgetMs);
        const float pressure = std::max(minimum[settings.quality & 3], (settings.effects & 2) ? tier_ : 0.f);
        constants.pressure = pressure;
        if (settings.quality == 3 && pressure < 0.25f) constants.fastReflections = 0;
        if (pressure >= 0.3f) {
            constants.fastReflections = 1;
            constants.reflectionFullRoughness = std::min(constants.reflectionFullRoughness, pressure >= 0.7f ? 0.18f : 0.35f);
            const unsigned divisor = pressure >= 0.7f ? 4 : 2;
            if (constants.rays) constants.rays = std::max(1u, constants.rays / divisor);
            if (constants.bounceRays) constants.bounceRays = std::max(1u, constants.bounceRays / divisor);
        }
        // Reduce reflection work in lockstep with the active FSR rectangle.
        if ((settings.effects & 128) && tier_ >= 0.8f && constants.reflectionNormalMode)
            constants.reflectionFullRoughness = 0;
        constants.skip = settings.skip;
        constants.ambientScale = settings.ambientScale;
        constants.particleCount = settings.reflection ? activeParticleCount_ : 0;
        std::copy_n(activeEmitters_.begin(), constants.emitterCount, constants.emitters);
        std::copy_n(activeParticles_.begin(), constants.particleCount, constants.particles);
        const bool cacheRadiance = (settings.reflection || settings.bounce) && useNativeColor;
        const bool clearRadiance = cacheRadiance && (!reflectionRadianceValid_ || !settings.historyValid || fresh || reflectionSourceChanged);
        std::memcpy(constants.lights, settings.lights, sizeof(constants.lights));
        for (unsigned i = 0; i < constants.lightCount; ++i) {
            auto& light = constants.lights[i];
            const auto found = textureSlots_.find(light.texture);
            light.texture = found == textureSlots_.end() ? 0 : found->second;
        }
        Bind(list, constants);
        if (cacheRadiance && clearRadiance) {
            // Whole table after a cut. Otherwise nothing is cleared: each entry carries the frame it was stored and
            // fades out with its age (rt_trace.hlsl RadianceLife), so a sample nobody sees again (a flashlight's spot, a
            // lamp that went dark) leaves, and the entries of a room seen together fade together
            const UINT zero[4]{};
            auto gpu = heap_->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += UINT64(ReflectionRadiance) * descriptorSize_;
            list->ClearUnorderedAccessViewUint(gpu, radianceClearHeap_->GetCPUDescriptorHandleForHeapStart(),
                reflectionRadiance_.Get(), zero, 0, nullptr);
            Barrier(list);
        }
        if (cacheRadiance) reflectionRadianceValid_ = true;
        // GPU time of each pass (TimingMarks around them), read back TimingRing calls later and logged every 600
        const unsigned timingCall = timingCall_++ % TimingRing;
        ReadTiming(timingCall);
        unsigned reached = 0;
        const auto mark = [&] {
            if (timing_) list->EndQuery(timing_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, timingCall * TimingMarks + reached);
            ++reached;
        };
        const auto finishTiming = [&] {
            if (!timing_) return;
            while (reached < TimingMarks) mark();
            list->ResolveQueryData(timing_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, timingCall * TimingMarks, TimingMarks,
                timingReadback_.Get(), UINT64(timingCall) * TimingMarks * 8);
            timingIssued_[timingCall] = true;
            timingMain_[timingCall] = settings.reflection != 0;
        };
        mark();
        const UINT groupsX = (traceWidth + 7) / 8, groupsY = (traceHeight + 7) / 8;
        if ((constants.effects & 1) && constants.lightCount) {
            list->SetPipelineState(grid_.Get());
            list->Dispatch(32, 1, 1);
            Barrier(list);
        }
        if ((constants.effects & 4) && settings.bounce && !settings.view) {
            list->SetPipelineState(probes_.Get());
            list->Dispatch(12, 1, 1);
            Barrier(list);
        }
        if ((settings.effects & 16) && !settings.view) {
            list->SetPipelineState(fogPass_.Get());
            list->Dispatch((width + 31) / 32, (height + 31) / 32, 1);
            Barrier(list);
        }
        if (gameShadows) {
            // Only the atlas blocks this frame's visible surfaces look along (rt_trace.hlsl MarkShadows)
            list->SetPipelineState(markShadows_.Get());
            list->Dispatch(groupsX, groupsY, 1);
            Barrier(list);
            list->SetPipelineState(shadowMaps_.Get());
            list->Dispatch((rt_link::ShadowWidth + 7) / 8, (rt_link::ShadowHeight + 7) / 8, 1);
        }
        mark();
        if (!settings.view && !settings.occlusion && !settings.bounce && !settings.reflection) {
            finishTiming();
            return true;
        }
        list->SetPipelineState(trace_.Get());
        list->Dispatch(groupsX, groupsY, 1);
        if (settings.view == 3) {
            finishTiming();
            return true;
        }
        Barrier(list);
        if (settings.reflection) {
            // The rough receivers' texels between the anchors, before Temporal reads them as this frame's rays
            list->SetPipelineState(fillReflection_.Get());
            list->Dispatch(groupsX, groupsY, 1);
            Barrier(list);
        }
        mark();
        list->SetPipelineState(temporal_.Get());
        list->Dispatch(groupsX, groupsY, 1);
        Barrier(list);
        if (settings.lampLight) ReportWorldLight(list);
        mark();
        if (settings.bounce) {
            // The bounce's a-trous passes (rt_trace.hlsl Atrous), each with its own constants; Spatial runs with the
            // last pass's, whose non-zero step tells it the bounce is filtered
            auto filter = constants;
            for (std::uint32_t pass = 0; pass < (pressure >= 0.7f ? 2u : 4u); ++pass) {
                filter.atrousStep = 1u << pass;
                filter.atrousPass = pass;
                Bind(list, filter);
                list->SetPipelineState(atrous_.Get());
                list->Dispatch(groupsX, groupsY, 1);
                Barrier(list);
            }
        }
        // Spatial also filters the reflection into the game's copy
        mark();
        if (settings.occlusion || settings.bounce || (settings.reflection && (constants.writeGame & 4))) {
            list->SetPipelineState(spatial_.Get());
            list->Dispatch(groupsX, groupsY, 1);
            Barrier(list);
        }
        finishTiming();
        if (settings.occlusion || settings.bounce) lastDiffuseFrame_ = settings.frame;
        if (settings.reflection) lastReflectionFrame_ = settings.frame;
        parity_ = constants.parity ^ 1;
        return true;
    }

    // The world light match (rt_trace.hlsl UpdateGains) of a frame or two before, read back while the GPU copies the
    // newest, logged every 300 traced frames
    // A call's pass times once its timestamps are surely back (TimingRing calls later), summed by whether the call
    // traced reflections (the frame's main call) or only the diffuse light
    void ReadTiming(unsigned call)
    {
        const bool mainCall = timingMain_[call];
        if (!timing_ && !timingTried_) {
            timingTried_ = true;
            D3D12_QUERY_HEAP_DESC queries{};
            queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            queries.Count = TimingRing * TimingMarks;
            if (SUCCEEDED(queue_->GetTimestampFrequency(&timingFrequency_)) && timingFrequency_ &&
                SUCCEEDED(device_->CreateQueryHeap(&queries, IID_PPV_ARGS(timing_.GetAddressOf()))))
                timingReadback_ = Buffer(D3D12_HEAP_TYPE_READBACK, UINT64(TimingRing) * TimingMarks * 8, D3D12_RESOURCE_STATE_COPY_DEST, false);
            if (!timingReadback_) timing_.Reset();
        }
        if (!timing_ || !timingIssued_[call]) return;
        timingIssued_[call] = false;
        const D3D12_RANGE range{SIZE_T(call) * TimingMarks * 8, SIZE_T(call + 1) * TimingMarks * 8};
        void* mapped = nullptr;
        if (FAILED(timingReadback_->Map(0, &range, &mapped)) || !mapped) return;
        std::uint64_t ticks[TimingMarks];
        std::memcpy(ticks, static_cast<const std::uint8_t*>(mapped) + range.Begin, sizeof(ticks));
        const D3D12_RANGE none{0, 0};
        timingReadback_->Unmap(0, &none);
        if (ticks[TimingMarks - 1] > ticks[0]) {
            const unsigned kind = mainCall ? 0 : 1;
            const float ms = float(double(ticks[TimingMarks - 1] - ticks[0]) * 1000.0 / double(timingFrequency_));
            costs_[kind] += 0.12f * (ms - costs_[kind]);
            costSerial_[kind] = timingCall_;
            const float total = costs_[kind] + (timingCall_ - costSerial_[1 - kind] <= 3 ? costs_[1 - kind] : 0.f);
            if (total > budgetMs_ * 1.08f) load_ = std::min(1.f, load_ + 0.025f);
            if (total < budgetMs_ * 0.85f) load_ = std::max(0.f, load_ - 0.008f);
            // Separate thresholds for entering and leaving each tier. Adjacent frames
            // should not oscillate between two sample counts or FSR rectangles.
            if (load_ >= 0.8f) tier_ = 1.f;
            else if (tier_ == 1.f && load_ < 0.63f) tier_ = 0.5f;
            else if (tier_ == 0.f && load_ >= 0.4f) tier_ = 0.5f;
            else if (load_ < 0.2f) tier_ = 0.f;
        }
        auto& sums = timingSums_[mainCall ? 0 : 1];
        for (unsigned i = 0; i + 1 < TimingMarks; ++i)
            if (ticks[i + 1] >= ticks[i]) sums[i] += double(ticks[i + 1] - ticks[i]) * 1000.0 / double(timingFrequency_);
        ++timingCalls_[mainCall ? 0 : 1];
        if (timingCalls_[0] + timingCalls_[1] < 600) return;
        for (unsigned kind = 0; kind < 2; ++kind) {
            if (!timingCalls_[kind]) continue;
            const double n = timingCalls_[kind];
            const auto& sum = timingSums_[kind];
            log_("Ray tracing GPU by pass over %u %s calls: lighting and shadow maps %.3f ms, trace %.3f, temporal %.3f, a-trous %.3f, "
                "spatial %.3f", timingCalls_[kind], kind == 0 ? "main" : "diffuse-only", sum[0] / n, sum[1] / n, sum[2] / n,
                sum[3] / n, sum[4] / n);
        }
        log_("DXR budget %.1f ms, filtered times %.2f + %.2f ms, pressure %.2f", budgetMs_, costs_[0], costs_[1], load_);
        timingCalls_ = {};
        timingSums_ = {};
    }

    void ReportWorldLight(ID3D12GraphicsCommandList* list)
    {
        if (gainReport_ && ++gainFrames_ % 300 == 0) {
            static const char* const names[2] = {"bounce", "reflections"};
            for (unsigned table = 0; table < 2; ++table) {
                const auto* words = gainReport_ + table * 16;
                float gain, ambient;
                std::memcpy(&gain, &words[4], 4);
                std::memcpy(&ambient, &words[5], 4);
                log_("Ray tracing world light %s: gain %.3f ambient %.4f; lit samples %u (screen %.1f, rebuilt %.1f, albedo %.1f), "
                    "unlit %u (screen %.1f, albedo %.1f); off-screen hits %u, black %u; sampled hits %u: on screen %u, "
                    "diffuse map %u, normal %u, emissive %u", names[table], gain, ambient, words[6],
                    words[0] / 1024.0, words[1] / 1024.0, words[10] / 1024.0, words[7], words[2] / 1024.0, words[3] / 1024.0,
                    words[8], words[9], words[11], words[12], words[13], words[14], words[15]);
            }
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = lampState_.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &barrier);
        list->CopyBufferRegion(gainReadback_.Get(), 0, lampState_.Get(), GainReportOffset, GainReportBytes);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
    }

    // The last Trace's result over an output in the unordered-access state: view 1 the occlusion on its left half,
    // 2 on all of it, 3 the alignment check, 4 the bounce
    ID3D12Resource* Fog() const { return fog_.Get(); }
    float Pressure() const { return tier_; }

    void Show(ID3D12GraphicsCommandList* list, ID3D12Resource* output, std::uint32_t width, std::uint32_t height, std::uint32_t view)
    {
        if (!occlusion_ || !output) return;
        if (output != outputView_) {
            WriteView(output, DXGI_FORMAT_R8G8B8A8_UNORM, OutputWrite);
            outputView_ = output;
        }
        Barrier(list);
        TraceConstants constants{};
        // The reflection's history is at the render size
        constants.traceSize[0] = view == 5 ? reflectionWidth_ : traceWidth_;
        constants.traceSize[1] = view == 5 ? reflectionHeight_ : traceHeight_;
        constants.outputSize[0] = width;
        constants.outputSize[1] = height;
        constants.view = view;
        constants.parity = parity_;
        Bind(list, constants);
        list->SetPipelineState(show_.Get());
        list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    }

    ~Scene()
    {
        if (fence_ && value_) WaitFor(value_);
        if (event_) CloseHandle(event_);
    }

    bool Ready() const { return device_ != nullptr; }

    // The top level of the last payload, for the trace to come
    ID3D12Resource* TopLevel() const { return built_ ? tlas_.Get() : nullptr; }

    // Reads a new payload, if there is one, and queues its builds
    void Update(rt_link::Header& header, const std::uint8_t* base)
    {
        if (!device_ || header.magic != rt_link::Magic || header.version != rt_link::Version || header.serial == header.seenSerial)
            return;
        const auto start = std::chrono::steady_clock::now();
        // Only transforms can be superseded. Meshes, materials and textures may be sent just once.
        if (built_ && header.epoch == epoch_ && !header.geometryBytes && !header.materialBytes && !header.textureBytes &&
            slotValues_[slot_] > fence_->GetCompletedValue()) return;
        header.seenSerial = header.serial;
        if (header.epoch != epoch_) {
            // A level went: nothing of the old one may be built on or traced again. The last frame's FSR list, which
            // traced the old top level, ran after the builds' own fence value: wait for the whole queue, or the bottom
            // levels freed below may still be read (a page fault that removes the device)
            if (value_) {
                Check(queue_->Signal(fence_.Get(), ++value_), "Signal");
                WaitFor(value_);
            }
            if (!blas_.empty()) log_("Ray tracing: epoch %u, %zu bottom levels dropped", header.epoch, blas_.size());
            blas_.clear();
            retired_.clear();
            alphaInfos_ = alphaUvs_ = alphaWords_ = 0;
            alphaStaging_.clear();
            normalWritten_ = 0;
            normalStaging_.clear();
            surfaceCount_ = 0;
            poseSurfaces_.clear();
            previousPose_.clear();
            load_ = tier_ = costs_[0] = costs_[1] = 0;
            timingIssued_.fill(false);
            textureSlots_.clear();
            materialCopies_.clear();
            materialUpload_.clear();
            textureWritten_ = texcoordsWritten_ = 0;
            reflectionRadianceValid_ = false;
            bounceKept_ = false;
            lastDiffuseFrame_ = lastReflectionFrame_ = 0;
            blasBytes_ = 0;
            triangles_ = 0;
            built_ = false;
            epoch_ = header.epoch;
        }
        Retire();

        const unsigned slot = slot_;
        slot_ = (slot_ + 1) % Slots;
        currentSlot_ = slot;
        if (slotValues_[slot]) WaitFor(slotValues_[slot]);
        Check(allocators_[slot]->Reset(), "Reset command allocator");
        Check(list_->Reset(allocators_[slot].Get(), nullptr), "Reset command list");

        // New geometries: one upload buffer each holds what the build reads, kept until the GPU has built from it
        const std::uint8_t* geometry = base + rt_link::GeometryOffset;
        const std::size_t geometryBytes = std::min<std::size_t>(header.geometryBytes, rt_link::GeometryBytes);
        std::size_t offset = 0;
        unsigned built = 0, rebuilt = 0;
        ++payloadSerial_;
        for (std::uint32_t i = 0; i < header.geometryCount; ++i) {
            if (offset + sizeof(rt_link::GeometryRecord) > geometryBytes) break;
            rt_link::GeometryRecord record;
            std::memcpy(&record, geometry + offset, sizeof(record));
            const bool dynamic = (record.triangleCount & rt_link::DynamicGeometry) != 0;
            const bool alpha = (record.vertexCount & rt_link::AlphaGeometry) != 0;
            const std::uint32_t flaggedVertices = record.vertexCount;
            record.triangleCount &= ~rt_link::DynamicGeometry;
            record.vertexCount &= ~rt_link::AlphaGeometry;
            // An alpha tested record: its texture coordinates, alpha record and texels after the indices
            const std::size_t uvAt = offset + sizeof(record) + std::size_t(record.vertexCount) * 12 + std::size_t(record.triangleCount) * 12;
            rt_link::AlphaRecord alphaRecord{};
            if (alpha) {
                const std::size_t recordAt = uvAt + std::size_t(record.triangleCount) * 24;
                if (recordAt + sizeof(alphaRecord) > geometryBytes) break;
                std::memcpy(&alphaRecord, geometry + recordAt, sizeof(alphaRecord));
                if (!alphaRecord.width || alphaRecord.width > rt_link::MaxAlphaSide ||
                    !alphaRecord.height || alphaRecord.height > rt_link::MaxAlphaSide || alphaRecord.reference > 255) break;
            }
            const std::size_t bytes = rt_link::RecordBytes(flaggedVertices, record.triangleCount, alphaRecord.width, alphaRecord.height);
            if (!record.vertexCount || !record.triangleCount || offset + bytes > geometryBytes) break;
            if (dynamic) {
                // A character's pose of this payload: the last one goes once the GPU is past this payload
                BuildPose(record, geometry + offset + sizeof(record));
                ++rebuilt;
            } else if (!blas_.contains(record.key)) {
                const std::uint32_t alphaIndex = alpha ? AddAlpha(geometry + uvAt, record.triangleCount, alphaRecord) : 0;
                BuildBottom(record, geometry + offset + sizeof(record), false, alphaIndex);
                ++built;
            }
            offset += bytes;
        }
        // The game sends a character's pose every third payload and places it with the last pose between: one whose
        // pose has not come for six (gone from view, or no longer drawn) is dropped
        for (auto it = blas_.begin(); it != blas_.end();) {
            if (it->second.dynamic && payloadSerial_ - it->second.lastPose > 6) {
                pending_.push_back({std::move(it->second.result), 0});
                if (const auto pose = poseSurfaces_.find(it->first); pose != poseSurfaces_.end()) {
                    // Keeps its surface and texture coordinates for when the character comes back
                    RetirePose(pose->second);
                    pose->second.builtVertices = pose->second.builtTriangles = 0;
                }
                it = blas_.erase(it);
            } else {
                ++it;
            }
        }
        built += rebuilt;
        UploadAlpha();
        UploadNormals();
        UpdateMaterials(header, base);
        if (built) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = nullptr;
            list_->ResourceBarrier(1, &barrier);
        }

        // The frame's instances over the bottom levels the helper has
        auto* descs = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(instanceMaps_[slot]);
        if (!descs) {
            const D3D12_RANGE none{0, 0};
            Check(instances_[slot]->Map(0, &none, &instanceMaps_[slot]), "Map instances");
            descs = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(instanceMaps_[slot]);
        }
        const auto* records = reinterpret_cast<const rt_link::InstanceRecord*>(base + rt_link::InstancesOffset);
        const std::uint32_t count = std::min<std::uint32_t>(header.instanceCount, std::uint32_t(rt_link::MaxInstances));
        std::array<std::uint32_t, rt_link::MaxInstances> tlasIndices;
        const auto emitterCount = std::min(header.emitterCount, rt_link::MaxEmitters);
        std::array<unsigned, FixtureLights> fixtureCounts{}, stripCounts{}, nearCounts{};
        decltype(previousPose_) nextPose;
        motionCount_ = 0;
        UINT placed = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto found = blas_.find(records[i].geometry);
            if (emitterCount) tlasIndices[i] = UINT32_MAX;
            if (found == blas_.end()) continue;
            D3D12_RAYTRACING_INSTANCE_DESC desc{};
            std::memcpy(desc.Transform, records[i].objectToWorld, sizeof(desc.Transform));
            // The alpha table's entry (one up), 0 for a solid geometry
            desc.InstanceID = found->second.alphaIndex;
            const bool level = (records[i].flags & rt_link::LevelInstance) != 0;
            const unsigned levelFlag = level ? rt_link::LevelHit : 0u;
            const unsigned propFlag = !level && !found->second.dynamic ? rt_link::PropHit : 0u;
            bool fixture = false;
            desc.InstanceMask = (records[i].flags & rt_link::OwnInstance) ? OwnBodyMask :
                LampInstanceMask(found->second, records[i], header, fixtureCounts, stripCounts, nearCounts, fixture);
            desc.InstanceContributionToHitGroupIndex = found->second.surface | levelFlag | propFlag |
                (fixture ? rt_link::FixtureHit : 0u);
            // A pose placed is in use (a body at rest out of view keeps its last pose without sending it again)
            if (found->second.dynamic) {
                found->second.lastPose = payloadSerial_;
                auto& at = nextPose[records[i].geometry];
                for (unsigned axis = 0; axis < 3; ++axis) at[axis] = desc.Transform[axis][3];
                const auto old = previousPose_.find(records[i].geometry);
                if (old != previousPose_.end() && motionCount_ < 256 && at != old->second) {
                    auto& delta = motion_[motionCount_++];
                    for (unsigned axis = 0; axis < 3; ++axis) delta[axis] = old->second[axis] - at[axis];
                    delta[3] = float(placed);
                }
            }
            desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            desc.AccelerationStructure = found->second.result->GetGPUVirtualAddress();
            if (emitterCount && found->second.emissiveSlot) tlasIndices[i] = placed;
            descs[placed++] = desc;
        }
        previousPose_.swap(nextPose);
        activeEmitterCount_ = 0;
        for (std::uint32_t i = 0; i < emitterCount; ++i) {
            auto emitter = header.emitters[i];
            if (emitter.instance >= count || tlasIndices[emitter.instance] == UINT32_MAX) continue;
            emitter.instance = tlasIndices[emitter.instance];
            activeEmitters_[activeEmitterCount_++] = emitter;
        }
        activeParticleCount_ = std::min(header.particleCount, rt_link::MaxParticles);
        std::copy_n(header.particles, activeParticleCount_, activeParticles_.begin());
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        build.Inputs.NumDescs = placed;
        build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        build.Inputs.InstanceDescs = instances_[slot]->GetGPUVirtualAddress();
        build.DestAccelerationStructureData = tlas_->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = tlasScratch_->GetGPUVirtualAddress();
        list_->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = tlas_.Get();
        list_->ResourceBarrier(1, &barrier);

        Check(list_->Close(), "Close command list");
        ID3D12CommandList* lists[] = {list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        Check(queue_->Signal(fence_.Get(), ++value_), "Signal");
        slotValues_[slot] = value_;
        for (auto& retired : pending_) retired.value = value_;
        retired_.insert(retired_.end(), std::make_move_iterator(pending_.begin()), std::make_move_iterator(pending_.end()));
        pending_.clear();
        built_ = true;

        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        header.state = rt_link::State::Ready;
        header.blasCount = std::uint32_t(blas_.size());
        header.instancesBuilt = placed;
        header.blasBytes = blasBytes_;
        header.triangles = triangles_;
        header.buildMs = float(ms);
        header.builds = builds_;

        ++statsPayloads_;
        statsBuilt_ += built;
        statsMs_ += ms;
        statsMaxMs_ = std::max(statsMaxMs_, ms);
        if (statsPayloads_ >= 600) {
            log_("Ray tracing over %u payloads: %u bottom levels built (%zu in all, %.1f MB, %llu triangles), %u instances in the "
                "last top level, CPU %.3f ms per payload on average, %.3f at most", statsPayloads_, statsBuilt_, blas_.size(),
                double(blasBytes_) / 1048576.0, (unsigned long long)triangles_, placed, statsMs_ / statsPayloads_, statsMaxMs_);
            log_("Ray tracing materials so far: %u received, %u applied; dropped: %u without their geometry, %u without a known "
                "texture, %u on a dynamic geometry, %u with another triangle count, %u past the texture coordinate space; "
                "%zu textures known", materialStats_[0], materialStats_[6], materialStats_[1], materialStats_[2],
                materialStats_[3], materialStats_[4], materialStats_[5], textureSlots_.size());
            for (unsigned i = 0; i < std::min(header.shadowLightCount, rt_link::ShadowLights); ++i) {
                const auto& light = header.lights[i];
                log_("Lamp shadow (%g,%g,%g) channel %u: excluded %u fixture meshes, %u ceiling strips, %u other compact meshes within 150 units",
                    light.position[0], light.position[1], light.position[2], i, fixtureCounts[i], stripCounts[i], nearCounts[i]);
            }
            statsPayloads_ = statsBuilt_ = 0;
            statsMs_ = statsMaxMs_ = 0;
        }
    }

private:
    static constexpr unsigned Slots = 3;

    // rt_trace.hlsl's cbuffer, register for register, in a 256-byte-aligned upload ring
    struct TraceConstants {
        float clipToWorld[4][4];
        float worldToClip[4][4];
        float previousWorldToClip[4][4];
        std::uint32_t renderSize[2];
        std::uint32_t traceSize[2];
        std::uint32_t outputSize[2];
        std::uint32_t frame;
        std::uint32_t view;
        float reach;
        float bias;
        std::uint32_t rays;
        std::uint32_t historyValid;
        float jitter[2];
        std::uint32_t parity;
        std::uint32_t writeGame;
        float previousEye[3];
        std::uint32_t wantBounce;
        float bounceReach;
        std::uint32_t bounceRays;
        std::uint32_t lightCount;
        std::uint32_t shadowFaceSize;
        std::uint32_t wantReflection;
        std::uint32_t wantOcclusion;
        std::uint32_t wantLampLight;
        std::uint32_t reflectionNormalMode;
        std::uint32_t colorInputs;
        std::uint32_t shadowLightCount;
        std::uint32_t reflectionHistoryValid;
        std::uint32_t emitterCount;
        rt_link::Light lights[rt_link::MaxLights];
        rt_link::Emitter emitters[rt_link::MaxEmitters];
        float previousJitter[2];
        std::uint32_t atrousStep;
        std::uint32_t atrousPass;
        float reflectionFullRoughness; // a receiver smoother than this traces its own reflection ray on the full grid
        float emissiveBoost;           // the bounce's light from glowing surfaces, times this
        std::uint32_t fastReflections; // smooth receivers on the full grid in a checkerboard, half of them a frame
        std::uint32_t skip; // live rt-skip: trace parts left out for a cost measurement
        float ambientScale; // the rebuilt ambient at hits, times this ([RayTracing] AmbientScale)
        std::uint32_t particleCount;
        std::uint32_t effects;
        float pressure;
        rt_link::Particle particles[rt_link::MaxParticles];
        float sky[4];
        std::uint32_t sceneEpoch, motionCount, spare[2];
        float motion[256][4];
    };
    static_assert(offsetof(TraceConstants, particles) % 16 == 0);
    static_assert(offsetof(TraceConstants, lights) == 20 * 16);
    static_assert(rt_link::MaxLights == 256 && rt_link::ShadowLights == 4); // rt_trace.hlsl's cbuffer and atlas channels
    static_assert(rt_link::MaxEmitters == 32 && offsetof(TraceConstants, emitters) == 20 * 16 + 256 * 128 &&
        offsetof(TraceConstants, previousJitter) == 20 * 16 + 256 * 128 + 32 * 48);
    static_assert(sizeof(TraceConstants) <= 65536); // a constant buffer view's limit
    // rt_trace.hlsl's lampState: 16 bytes a registry slot (generation, frames judged dark, receivers seen this frame),
    // then the world light match of the bounce and the reflections (64 bytes each: this frame's sums, gain, ambient),
    // then the last frame's copy of both, which is read back for the log
    static_assert(rt_link::LightSlots == 1024);
    static constexpr UINT64 GainReportOffset = rt_link::LightSlots * 16 + 128, GainReportBytes = 128;
    // then the lamp shadow atlas's block mask (rt_trace.hlsl MarkShadows): a frame number per 8x8 block and lamp
    static constexpr UINT64 ShadowMaskOffset = GainReportOffset + GainReportBytes;
    static constexpr UINT64 ShadowMaskBytes = UINT64(rt_link::ShadowWidth / 8) * (rt_link::ShadowHeight / 8) * rt_link::ShadowLights * 4;
    static_assert(rt_link::ShadowLights == 4 && rt_link::ShadowFaceSize == 1024); // rt_grid.hlsli
    static constexpr UINT64 LampStateBytes = ShadowMaskOffset + ShadowMaskBytes +
        2048 * 32 + 2048 * 6 * 32 + 2 * 65536 * 16; // grid, directional probes, two reservoir banks
    static constexpr unsigned ConstantStride = (sizeof(TraceConstants) + 255) & ~255u;
    static constexpr unsigned ConstantEntries = 64;
    static constexpr unsigned RadianceSide = 1024; // one table's side, as rt_trace.hlsl's world-space radiance cache

    // The table rt_trace.hlsl reads: t1 depth, t2 scene, then u0 occlusion, u1 output, u2 raw, u3 and u4 the
    // histories, u5 the game's occlusion, u6 raw bounce, u7 and u8 its histories, u9 the game's bounce
    enum Descriptor : unsigned { DepthRead, ColorRead, AlphaInfoRead, AlphaUvRead, AlphaTexelsRead, NormalRead, ReflectionNormalRead,
        MaterialRead, NativeColorRead, ReflectionSpecularRead, ReflectionSourceRead, AmbientColorRead,
        OcclusionWrite, OutputWrite, RawWrite, HistoryA, HistoryB, GameOcclusion, BounceRaw, BounceA, BounceB, GameBounce,
        ReflectionRaw, GameReflection, GameShadows, ReflectionRadiance, ReflectionGuide, ReflectionHistoryA, ReflectionHistoryB,
        ReflectionGeometryA, ReflectionGeometryB, LampState, ReflectionMotion, FogWrite, DescriptorCount };
    static constexpr unsigned ReadDescriptors = AmbientColorRead + 1;

    void CreateTracing()
    {
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = ReadDescriptors;
        ranges[0].BaseShaderRegister = 1;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = DescriptorCount - ReadDescriptors;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = ReadDescriptors;
        D3D12_ROOT_PARAMETER parameters[3]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        parameters[0].Descriptor.ShaderRegister = 0;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        parameters[1].Descriptor.ShaderRegister = 0;
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[2].DescriptorTable.NumDescriptorRanges = 2;
        parameters[2].DescriptorTable.pDescriptorRanges = ranges;
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 3;
        desc.pParameters = parameters;
        ComPtr<ID3DBlob> blob, errors;
        if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.GetAddressOf(), errors.GetAddressOf()))) {
            throw std::runtime_error(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "Serialize the ray tracing root signature");
        }
        Check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root_.GetAddressOf())),
            "Create the ray tracing root signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
        pipeline.pRootSignature = root_.Get();
        pipeline.CS = {RtFogShader, sizeof(RtFogShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(fogPass_.GetAddressOf())), "Volumetric light");
        pipeline.CS = {RtBuildGridShader, sizeof(RtBuildGridShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(grid_.GetAddressOf())), "Light grid");
        pipeline.CS = {RtUpdateProbesShader, sizeof(RtUpdateProbesShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(probes_.GetAddressOf())), "Probe update");
        pipeline.CS = {RtTraceShader, sizeof(RtTraceShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(trace_.GetAddressOf())), "Create the trace pipeline");
        pipeline.CS = {RtFillReflectionShader, sizeof(RtFillReflectionShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(fillReflection_.GetAddressOf())),
            "Create the reflection fill pipeline");
        pipeline.CS = {RtTemporalShader, sizeof(RtTemporalShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(temporal_.GetAddressOf())), "Create the temporal pipeline");
        pipeline.CS = {RtSpatialShader, sizeof(RtSpatialShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(spatial_.GetAddressOf())), "Create the spatial pipeline");
        pipeline.CS = {RtAtrousShader, sizeof(RtAtrousShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(atrous_.GetAddressOf())), "Create the a-trous pipeline");
        pipeline.CS = {RtShowShader, sizeof(RtShowShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(show_.GetAddressOf())), "Create the show pipeline");
        pipeline.CS = {RtMarkShadowsShader, sizeof(RtMarkShadowsShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(markShadows_.GetAddressOf())), "Create the shadow mask pipeline");
        pipeline.CS = {RtShadowMapsShader, sizeof(RtShadowMapsShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(shadowMaps_.GetAddressOf())), "Create the lamp shadow pipeline");

        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.NumDescriptors = DescriptorCount;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(heap_.GetAddressOf())), "Create the ray tracing descriptor heap");
        descriptorSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // Null views until the real ones are known: the table is bound whole
        ReadView(nullptr, DXGI_FORMAT_R32_FLOAT, DepthRead);
        ReadView(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, ColorRead);
        ReadView(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, ReflectionNormalRead);
        ReadView(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, ReflectionSourceRead);
        ReadView(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, NativeColorRead);
        ReadView(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, AmbientColorRead);
        ReadView(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, ReflectionSpecularRead);
        WriteView(nullptr, DXGI_FORMAT_R16_FLOAT, OcclusionWrite);
        WriteView(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, OutputWrite);
        WriteView(nullptr, DXGI_FORMAT_R16_FLOAT, RawWrite);
        for (auto index : {HistoryA, HistoryB, GameOcclusion, BounceRaw, BounceA, BounceB, GameBounce,
                ReflectionRaw, GameReflection, GameShadows, ReflectionGuide, ReflectionHistoryA, ReflectionHistoryB,
                ReflectionGeometryA, ReflectionGeometryB, ReflectionMotion, FogWrite})
            WriteView(nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT, index);
        heap.NumDescriptors = 1;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        Check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(radianceClearHeap_.GetAddressOf())),
            "Create the reflection radiance clear heap");
        D3D12_UNORDERED_ACCESS_VIEW_DESC radianceView{};
        radianceView.Format = DXGI_FORMAT_R32_UINT;
        radianceView.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        // Two tables, one above the other; each entry two words side by side (light, the frame it was stored)
        reflectionRadiance_ = Texture(2 * RadianceSide, 2 * RadianceSide, radianceView.Format);
        device_->CreateUnorderedAccessView(reflectionRadiance_.Get(), nullptr, &radianceView,
            radianceClearHeap_->GetCPUDescriptorHandleForHeapStart());
        WriteView(reflectionRadiance_.Get(), radianceView.Format, ReflectionRadiance);

        // The alpha buffers and their raw views
        alphaInfo_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, AlphaInfoBytes, D3D12_RESOURCE_STATE_COMMON, false);
        alphaUv_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, AlphaUvBytes, D3D12_RESOURCE_STATE_COMMON, false);
        alphaTexels_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, AlphaTexelBytes, D3D12_RESOURCE_STATE_COMMON, false);
        RawView(alphaInfo_.Get(), AlphaInfoBytes, AlphaInfoRead);
        RawView(alphaUv_.Get(), AlphaUvBytes, AlphaUvRead);
        RawView(alphaTexels_.Get(), AlphaTexelBytes, AlphaTexelsRead);
        surfaceNormals_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, NormalBytes, D3D12_RESOURCE_STATE_COMMON, false);
        RawView(surfaceNormals_.Get(), NormalBytes, NormalRead);
        materialData_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, MaterialDataBytes, D3D12_RESOURCE_STATE_COMMON, false);
        RawView(materialData_.Get(), MaterialDataBytes, MaterialRead);
        // Zeroed at creation (a committed resource): no slot known, gains not measured yet (read as 1)
        lampState_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, LampStateBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
        D3D12_UNORDERED_ACCESS_VIEW_DESC lampView{};
        lampView.Format = DXGI_FORMAT_R32_TYPELESS;
        lampView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        lampView.Buffer.NumElements = UINT(LampStateBytes / 4);
        lampView.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(lampState_.Get(), nullptr, &lampView, Cpu(LampState));
        gainReadback_ = Buffer(D3D12_HEAP_TYPE_READBACK, GainReportBytes, D3D12_RESOURCE_STATE_COPY_DEST, false);
        const D3D12_RANGE whole{0, SIZE_T(GainReportBytes)};
        void* mapped = nullptr;
        Check(gainReadback_->Map(0, &whole, &mapped), "Map the world light report");
        gainReport_ = static_cast<const std::uint32_t*>(mapped);

        // The constants' ring, mapped for good
        constants_ = Buffer(D3D12_HEAP_TYPE_UPLOAD, ConstantEntries * ConstantStride, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        const D3D12_RANGE none{0, 0};
        Check(constants_->Map(0, &none, reinterpret_cast<void**>(&constantsMap_)), "Map the ray tracing constants");

        // The passes load from the 16-bit textures they write: one channel is always allowed, four need this
        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) ||
            !options.TypedUAVLoadAdditionalFormats)
            throw std::runtime_error("no typed UAV loads of 16-bit four-channel textures on this GPU or driver");
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(Descriptor index) const
    {
        auto handle = heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(index) * descriptorSize_;
        return handle;
    }

    void WriteView(ID3D12Resource* resource, DXGI_FORMAT format, Descriptor index)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC write{};
        write.Format = format;
        write.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(resource, nullptr, &write, Cpu(index));
    }

    static void Barrier(ID3D12GraphicsCommandList* list)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = nullptr;
        list->ResourceBarrier(1, &barrier);
    }

    void ReadView(ID3D12Resource* resource, DXGI_FORMAT format, Descriptor index)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(resource, &view, Cpu(index));
    }

    void RawView(ID3D12Resource* buffer, std::uint64_t bytes, Descriptor index)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32_TYPELESS;
        view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Buffer.NumElements = UINT(bytes / 4);
        view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device_->CreateShaderResourceView(buffer, &view, Cpu(index));
    }

    // The next entry of the ring: a few entries a frame, 64 of them, far more than the frames the GPU is behind
    void Bind(ID3D12GraphicsCommandList* list, const TraceConstants& constants)
    {
        const unsigned entry = constantEntry_++ % ConstantEntries;
        std::memcpy(constantsMap_ + entry * ConstantStride, &constants, sizeof(constants));
        ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_.Get());
        list->SetComputeRootConstantBufferView(0, constants_->GetGPUVirtualAddress() + entry * ConstantStride);
        list->SetComputeRootShaderResourceView(1, tlas_->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(2, heap_->GetGPUDescriptorHandleForHeapStart());
    }

    // In the unordered-access state for good: every pass reads and writes these with loads and stores
    ComPtr<ID3D12Resource> Texture(std::uint32_t width, std::uint32_t height, DXGI_FORMAT format)
    {
        const D3D12_HEAP_PROPERTIES properties{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> resource;
        Check(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr, IID_PPV_ARGS(resource.GetAddressOf())), "Create texture");
        return resource;
    }

    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> fogPass_, grid_, probes_, trace_, fillReflection_, temporal_, spatial_, show_, shadowMaps_, atrous_, markShadows_;
    ComPtr<ID3D12DescriptorHeap> heap_;
    ComPtr<ID3D12DescriptorHeap> radianceClearHeap_;
    UINT descriptorSize_ = 0;
    ComPtr<ID3D12Resource> occlusion_, raw_, history_[2], bounceRaw_, bounce_[2], reflectionRaw_;
    ComPtr<ID3D12Resource> reflectionGuide_, reflectionMotion_, fog_, reflectionHistory_[2], reflectionGeometry_[2];
    ComPtr<ID3D12Resource> constants_;
    ComPtr<ID3D12Resource> reflectionRadiance_;
    ComPtr<ID3D12Resource> lampState_, gainReadback_;
    const std::uint32_t* gainReport_ = nullptr;
    std::uint32_t gainFrames_ = 0;
    bool reflectionRadianceValid_ = false;
    std::uint8_t* constantsMap_ = nullptr;
    unsigned constantEntry_ = 0;
    bool bounceKept_ = false;
    bool hadReflectionSource_ = false;
    bool diffuseNativeColor_ = false, reflectionNativeColor_ = false;
    std::uint32_t parity_ = 0;
    std::uint64_t lastDiffuseFrame_ = 0, lastReflectionFrame_ = 0;
    std::uint32_t traceWidth_ = 0, traceHeight_ = 0;          // the occlusion's and the bounce's, half the render size
    std::uint32_t reflectionWidth_ = 0, reflectionHeight_ = 0; // the reflections', the render size
    ID3D12Resource* depthView_ = nullptr;
    ID3D12Resource* outputView_ = nullptr;
    ID3D12Resource* gameView_ = nullptr;
    ID3D12Resource* gameBounceView_ = nullptr;
    ID3D12Resource* gameReflectionView_ = nullptr;
    ID3D12Resource* gameShadowsView_ = nullptr;
    ID3D12Resource* reflectionNormalsView_ = nullptr;
    ID3D12Resource* reflectionSpecularView_ = nullptr;
    ID3D12Resource* colorView_ = nullptr;
    ID3D12Resource* nativeColorView_ = nullptr;
    ID3D12Resource* reflectionSourceView_ = nullptr;
    ID3D12Resource* ambientColorView_ = nullptr;

    std::unordered_map<std::uint64_t, std::array<float, 3>> previousPose_;
    float motion_[256][4]{};
    unsigned motionCount_ = 0;
    std::uint64_t motionSerial_ = 0;
    std::uint64_t payloadSerial_ = 0;
    // Pass timing: marks before the lamp shadow maps, the trace, the temporal pass, the a-trous passes, the spatial
    // pass and after it
    static constexpr unsigned TimingMarks = 6, TimingRing = 8;
    ComPtr<ID3D12QueryHeap> timing_;
    ComPtr<ID3D12Resource> timingReadback_;
    UINT64 timingFrequency_ = 0;
    bool timingTried_ = false;
    float load_ = 0, tier_ = 0, budgetMs_ = 10, costs_[2]{};
    unsigned costSerial_[2]{};
    unsigned timingCall_ = 0;
    std::array<bool, TimingRing> timingIssued_{}, timingMain_{};
    std::array<std::array<double, TimingMarks - 1>, 2> timingSums_{};
    std::array<unsigned, 2> timingCalls_{};
    // A character pose's surface (texture and coordinates, which do not change with the pose), kept across its rebuilds
    // Its buffers too: the bottom level is built once and then updated in place (a refit) while the vertex and triangle
    // counts stay, from an upload buffer per payload slot. Creating the upload, result and scratch buffers for every
    // pose took the helper from under 1 to 33 ms a payload with a few bodies in view
    struct PoseSurface {
        std::uint32_t surface = 0, texcoords = 0, triangles = 0;
        ComPtr<ID3D12Resource> result, scratch;
        std::array<ComPtr<ID3D12Resource>, 3> uploads; // one per payload slot (Slots)
        std::uint32_t builtVertices = 0, builtTriangles = 0;
    };
    unsigned currentSlot_ = 0;
    std::unordered_map<std::uint64_t, PoseSurface> poseSurfaces_;
    struct Bottom {
        ComPtr<ID3D12Resource> result;
        float center[3]{}, extent[3]{}; // local bounds of a rigid mesh
        bool dynamic = false;   // a character's pose, rebuilt whenever a new one comes
        std::uint64_t lastPose = 0; // the payload its pose last came in
        std::uint32_t alphaIndex = 0; // its alpha table entry plus one, 0 solid
        std::uint32_t normalBase = 0; // first packed triangle normal plus one
        std::uint32_t surface = 0;
        std::uint32_t triangles = 0;
        std::uint32_t texcoords = 0;
        std::uint32_t emissiveSlot = 0;
    };

    // Six light-specific visibility bits, bit 6 for the player's own pieces (reflection rays alone take it, every other
    // ray leaves it out) and bit 7, which keeps a fixture visible to other rays and the lamps after the sixth.
    static constexpr unsigned FixtureLights = 6, OwnBodyMask = 1u << 6;
    static_assert(rt_link::ShadowLights <= FixtureLights);
    static unsigned LampInstanceMask(const Bottom& mesh, const rt_link::InstanceRecord& instance,
        const rt_link::Header& header, std::array<unsigned, FixtureLights>& counts,
        std::array<unsigned, FixtureLights>& strips, std::array<unsigned, FixtureLights>& nearby, bool& fixture)
    {
        if (mesh.dynamic || mesh.alphaIndex)
            return 0xff;
        float center[3], extent[3];
        for (unsigned i = 0; i < 3; ++i) {
            const auto& row = instance.objectToWorld[i];
            center[i] = row[3];
            extent[i] = 0;
            for (unsigned j = 0; j < 3; ++j) {
                center[i] += row[j] * mesh.center[j];
                extent[i] += std::abs(row[j]) * mesh.extent[j];
            }
        }
        const bool compact = std::max({extent[0], extent[1], extent[2]}) <= 96.0f &&
            (mesh.emissiveSlot || !(instance.flags & rt_link::LevelInstance));
        // A fluorescent housing can be part of the static level with no emission map. Match a thin, narrow strip
        // directly above the light so a point standing in for the tube cannot project its housing along the ceiling.
        // A ceiling, wall, grate or pipe run ordinarily exceeds these width, height or length limits.
        const unsigned along = extent[0] > extent[2] ? 0 : 2;
        const unsigned across = 2 - along;
        const bool ceilingStrip = extent[along] >= 50.0f && extent[along] <= 160.0f &&
            extent[across] >= 5.0f && extent[across] <= 24.0f && extent[along] >= 3.0f * extent[across] &&
            extent[1] <= 12.0f;
        if (!compact && !ceilingStrip) return 0xff;
        unsigned mask = 0xff;
        // Every lamp marks its fixture for the bounce (no extra glow gain there); only the first FixtureLights have
        // visibility bits of their own
        for (unsigned i = 0; i < std::min(header.lightCount, rt_link::MaxLights); ++i) {
            const auto& light = header.lights[i];
            // A fill lamp has no fixture: it stands in for light bounced or spilled (one inside a vending machine
            // would have taken its glow away)
            if (light.flags & rt_link::LightFill) continue;
            float boxDistance2 = 0, centerDistance2 = 0;
            if (compact) for (unsigned axis = 0; axis < 3; ++axis) {
                const float offset = center[axis] - light.position[axis];
                const float outside = std::max(0.0f, std::abs(offset) - extent[axis]);
                boxDistance2 += outside * outside;
                centerDistance2 += offset * offset;
            }
            // Hanging pendant/saucer fixtures include their ceiling rod in the bbox, putting the bbox center 30-55 units
            // above the bulb while the bulb still sits inside/within 16 units of the box.
            if (compact && boxDistance2 <= 16 * 16 && (mesh.emissiveSlot || centerDistance2 <= 64 * 64)) {
                fixture = true;
                if (i < FixtureLights) {
                    mask &= ~(1u << i);
                    ++counts[i];
                }
                continue;
            }
            if (i >= FixtureLights) continue;
            const float below = center[1] - extent[1] - light.position[1];
            if (ceilingStrip && below >= -4.0f && below <= 32.0f &&
                std::abs(center[along] - light.position[along]) <= extent[along] * 0.8f &&
                std::abs(center[across] - light.position[across]) <= extent[across] + 4.0f) {
                mask &= ~(1u << i);
                ++strips[i];
            } else if (compact && centerDistance2 <= 150 * 150) {
                // Not left out but close: a copy of the shade at another place (a swinging lamp) would show here
                ++nearby[i];
            }
        }
        return mask;
    }

    static constexpr std::size_t NormalBytes = 8u << 20;
    ComPtr<ID3D12Resource> surfaceNormals_;
    std::vector<std::uint32_t> normalStaging_;
    std::size_t normalWritten_ = 0;
    D3D12_RESOURCE_STATES normalState_ = D3D12_RESOURCE_STATE_COMMON;

    // rt_trace.hlsl indexes the first two tables by one-based surface and texture slots.
    static constexpr unsigned MaxSurfaces = 65536, MaxTextures = 16384;
    static_assert(MaxSurfaces < rt_link::FixtureHit);
    static_assert(MaxTextures <= 0xffff); // two texture slots in the surface's third word
    static constexpr std::size_t TextureTable = MaxSurfaces * 16;
    static constexpr std::size_t TexcoordData = TextureTable + MaxTextures * 16;
    static constexpr std::size_t TexcoordCapacity = 24u << 20;
    static constexpr std::size_t TextureData = TexcoordData + TexcoordCapacity;
    // Up to 512 a side: a level's few hundred textures. The raw view stays under its 2^27 elements
    static constexpr std::size_t TextureCapacity = 256u << 20;
    static constexpr std::size_t MaterialDataBytes = TextureData + TextureCapacity;
    ComPtr<ID3D12Resource> materialData_;
    D3D12_RESOURCE_STATES materialState_ = D3D12_RESOURCE_STATE_COMMON;
    unsigned surfaceCount_ = 0;
    // Material records: received, without geometry, without texture, dynamic, triangle count, no space, applied
    std::array<unsigned, 7> materialStats_{};
    std::unordered_map<std::uint32_t, std::uint32_t> textureSlots_;
    std::array<rt_link::Emitter, rt_link::MaxEmitters> activeEmitters_{};
    std::uint32_t activeEmitterCount_ = 0;
    std::array<rt_link::Particle, rt_link::MaxParticles> activeParticles_{};
    std::uint32_t activeParticleCount_ = 0;
    std::size_t textureWritten_ = 0, texcoordsWritten_ = 0;
    struct MaterialCopy { std::size_t destination, offset, bytes; };
    std::vector<MaterialCopy> materialCopies_;
    std::vector<std::uint8_t> materialUpload_;

    void StageMaterial(std::size_t destination, const void* input, std::size_t bytes)
    {
        const auto offset = materialUpload_.size();
        materialUpload_.resize(offset + bytes);
        std::memcpy(materialUpload_.data() + offset, input, bytes);
        materialCopies_.push_back({destination, offset, bytes});
    }

    void UpdateMaterials(const rt_link::Header& header, const std::uint8_t* base)
    {
        const auto textureBytes = std::min<std::size_t>(header.textureBytes, rt_link::TextureBytes);
        for (std::size_t offset = 0; offset + sizeof(rt_link::TextureRecord) <= textureBytes;) {
            rt_link::TextureRecord record;
            std::memcpy(&record, base + rt_link::TexturesOffset + offset, sizeof(record));
            offset += sizeof(record);
            const auto faces = record.faces & ~rt_link::TextureSrgb;
            if (!record.id || !record.width || !record.height || record.width > rt_link::MaxTextureSide ||
                record.height > rt_link::MaxTextureSide || (faces != 1 && faces != 6)) break;
            const auto bytes = std::size_t(record.width) * record.height * faces * 4;
            if (offset + bytes > textureBytes) break;
            if (!textureSlots_.contains(record.id) && textureSlots_.size() < MaxTextures && textureWritten_ + bytes <= TextureCapacity) {
                const auto slot = static_cast<std::uint32_t>(textureSlots_.size() + 1);
                textureSlots_.emplace(record.id, slot);
                const auto destination = TextureData + textureWritten_;
                const std::uint32_t info[]{static_cast<std::uint32_t>(destination), record.width, record.height, record.faces};
                StageMaterial(TextureTable + (slot - 1) * 16, info, sizeof(info));
                StageMaterial(destination, base + rt_link::TexturesOffset + offset, bytes);
                textureWritten_ += bytes;
            }
            offset += bytes;
        }

        const auto materialBytes = std::min<std::size_t>(header.materialBytes, rt_link::MaterialBytes);
        for (std::size_t offset = 0; offset + sizeof(rt_link::MaterialRecord) <= materialBytes;) {
            rt_link::MaterialRecord record;
            std::memcpy(&record, base + rt_link::MaterialsOffset + offset, sizeof(record));
            offset += sizeof(record);
            const auto bytes = std::size_t(record.triangles) * 24;
            if (!bytes || offset + bytes > materialBytes) break;
            const auto geometry = blas_.find(record.geometry);
            const auto diffuse = textureSlots_.find(record.diffuse);
            const auto emissive = textureSlots_.find(record.emissive);
            const auto specular = textureSlots_.find(record.specular);
            ++materialStats_[0];
            if (geometry == blas_.end()) ++materialStats_[1];
            else if (diffuse == textureSlots_.end() && emissive == textureSlots_.end()) ++materialStats_[2];
            else if (!geometry->second.surface) ++materialStats_[3];
            else if (geometry->second.triangles != record.triangles) ++materialStats_[4];
            if (geometry != blas_.end() && (diffuse != textureSlots_.end() || emissive != textureSlots_.end())) {
                auto& bottom = geometry->second;
                if (bottom.surface && bottom.triangles == record.triangles) {
                    if (!bottom.texcoords && texcoordsWritten_ + bytes > TexcoordCapacity) ++materialStats_[5];
                    if (!bottom.texcoords && texcoordsWritten_ + bytes <= TexcoordCapacity) {
                        bottom.texcoords = static_cast<std::uint32_t>(TexcoordData + texcoordsWritten_);
                        StageMaterial(bottom.texcoords, base + rt_link::MaterialsOffset + offset, bytes);
                        texcoordsWritten_ += bytes;
                        if (bottom.dynamic) poseSurfaces_[record.geometry].texcoords = bottom.texcoords;
                    }
                    if (bottom.texcoords) {
                        const std::uint32_t diffuseSlot = diffuse == textureSlots_.end() ? 0 : diffuse->second;
                        const std::uint32_t emissiveSlot = emissive == textureSlots_.end() ? 0 : emissive->second;
                        bottom.emissiveSlot = emissiveSlot;
                        const std::uint32_t specularSlot = specular == textureSlots_.end() ? 0 : specular->second;
                        // The ambient as RGB565 and the specular map's slot above it (rt_trace.hlsl RebuiltLight)
                        const std::uint32_t ambient565 = record.ambient ? ((record.ambient & 0xff) >> 3) |
                            (((record.ambient >> 8 & 0xff) >> 2) << 5) | (((record.ambient >> 16 & 0xff) >> 3) << 11) : 0;
                        const std::uint32_t surface[]{bottom.normalBase, bottom.texcoords,
                            diffuseSlot | (emissiveSlot << 16), ambient565 | (specularSlot << 16)};
                        StageMaterial((bottom.surface - 1) * 16, surface, sizeof(surface));
                        ++materialStats_[6];
                    }
                }
            }
            offset += bytes;
        }
        if (materialCopies_.empty()) return;

        auto upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, materialUpload_.size(), D3D12_RESOURCE_STATE_GENERIC_READ, false);
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        Check(upload->Map(0, &none, &mapped), "Map DXR materials");
        std::memcpy(mapped, materialUpload_.data(), materialUpload_.size());
        upload->Unmap(0, nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {materialData_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            materialState_, D3D12_RESOURCE_STATE_COPY_DEST};
        list_->ResourceBarrier(1, &barrier);
        for (const auto& copy : materialCopies_)
            list_->CopyBufferRegion(materialData_.Get(), copy.destination, upload.Get(), copy.offset, copy.bytes);
        materialState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = materialState_;
        list_->ResourceBarrier(1, &barrier);
        materialCopies_.clear();
        materialUpload_.clear();
        pending_.push_back({std::move(upload), 0});
    }

    std::uint32_t AddNormals(const rt_link::GeometryRecord& record, const std::uint8_t* data)
    {
        const auto start = normalWritten_ + normalStaging_.size();
        if (start + record.triangleCount > NormalBytes / sizeof(std::uint32_t)) return 0;
        const auto* indices = data + std::size_t(record.vertexCount) * 12;
        for (std::uint32_t triangle = 0; triangle < record.triangleCount; ++triangle) {
            std::uint32_t index[3];
            std::memcpy(index, indices + std::size_t(triangle) * 12, sizeof(index));
            std::uint32_t packed = 0;
            if (std::max({index[0], index[1], index[2]}) < record.vertexCount) {
                float v[3][3];
                for (unsigned i = 0; i < 3; ++i) std::memcpy(v[i], data + std::size_t(index[i]) * 12, sizeof(v[i]));
                float a[3], b[3];
                for (unsigned i = 0; i < 3; ++i) {
                    a[i] = v[1][i] - v[0][i];
                    b[i] = v[2][i] - v[0][i];
                }
                const float n[3]{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
                const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                if (std::isfinite(length) && length > 0) {
                    for (unsigned i = 0; i < 3; ++i)
                        packed |= std::uint32_t(std::lround(127 * n[i] / length) + 128) << (8 * i);
                }
            }
            normalStaging_.push_back(packed);
        }
        return static_cast<std::uint32_t>(start + 1);
    }

    void UploadNormals()
    {
        if (normalStaging_.empty()) return;
        const auto bytes = normalStaging_.size() * sizeof(std::uint32_t);
        auto upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        Check(upload->Map(0, &none, &mapped), "Map triangle normals");
        std::memcpy(mapped, normalStaging_.data(), bytes);
        upload->Unmap(0, nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {surfaceNormals_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            normalState_, D3D12_RESOURCE_STATE_COPY_DEST};
        list_->ResourceBarrier(1, &barrier);
        list_->CopyBufferRegion(surfaceNormals_.Get(), normalWritten_ * sizeof(std::uint32_t), upload.Get(), 0, bytes);
        normalState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = normalState_;
        list_->ResourceBarrier(1, &barrier);
        normalWritten_ += normalStaging_.size();
        normalStaging_.clear();
        pending_.push_back({std::move(upload), 0});
    }

    // The alpha tested geometries' texture coordinates and alpha texels. The uint4 table holds the first
    // texture coordinate, first texel word, texture width, and height packed with AlphaRef in the upper 16 bits.
    // The buffers are appended as geometry arrives and start over at each epoch.
    static constexpr std::uint64_t AlphaInfoBytes = 65536ull * 16, AlphaUvBytes = 32ull << 20, AlphaTexelBytes = 128ull << 20; // up to 128 images of 1024x1024
    struct AlphaStaging {
        std::vector<std::uint32_t> infos, uvs, words;
        std::uint64_t infoStart = 0, uvStart = 0, wordStart = 0;
        void clear() { infos.clear(); uvs.clear(); words.clear(); }
    } alphaStaging_;
    std::uint64_t alphaInfos_ = 0, alphaUvs_ = 0, alphaWords_ = 0;
    ComPtr<ID3D12Resource> alphaInfo_, alphaUv_, alphaTexels_;
    D3D12_RESOURCE_STATES alphaState_ = D3D12_RESOURCE_STATE_COMMON;

    // The new entry's index plus one, or 0 (solid) once the buffers are full
    std::uint32_t AddAlpha(const std::uint8_t* data, std::uint32_t triangles, const rt_link::AlphaRecord& alpha)
    {
        if (!alphaInfo_) return 0;
        const std::uint64_t uvCount = std::uint64_t(triangles) * 6;
        const std::uint64_t wordCount = rt_link::AlphaWords(alpha.width, alpha.height);
        if ((alphaInfos_ + 1) * 16 > AlphaInfoBytes || (alphaUvs_ + uvCount) * 4 > AlphaUvBytes ||
            (alphaWords_ + wordCount) * 4 > AlphaTexelBytes) return 0;
        if (alphaStaging_.infos.empty()) {
            alphaStaging_.infoStart = alphaInfos_;
            alphaStaging_.uvStart = alphaUvs_;
            alphaStaging_.wordStart = alphaWords_;
        }
        const std::uint32_t info[4] = {std::uint32_t(alphaUvs_), std::uint32_t(alphaWords_), alpha.width,
            alpha.height | (alpha.reference << 16)};
        alphaStaging_.infos.insert(alphaStaging_.infos.end(), info, info + 4);
        const auto oldUvs = alphaStaging_.uvs.size();
        alphaStaging_.uvs.resize(oldUvs + uvCount);
        std::memcpy(alphaStaging_.uvs.data() + oldUvs, data, uvCount * 4);
        const auto oldWords = alphaStaging_.words.size();
        alphaStaging_.words.resize(oldWords + wordCount);
        std::memcpy(alphaStaging_.words.data() + oldWords, data + uvCount * 4 + sizeof(alpha), wordCount * 4);
        alphaUvs_ += uvCount;
        alphaWords_ += wordCount;
        return std::uint32_t(++alphaInfos_);
    }

    // This payload's alpha data into the GPU's buffers, recorded ahead of its builds' use (the trace reads them)
    void UploadAlpha()
    {
        if (alphaStaging_.infos.empty()) return;
        const std::uint64_t infoBytes = alphaStaging_.infos.size() * 4, uvBytes = alphaStaging_.uvs.size() * 4,
            wordBytes = alphaStaging_.words.size() * 4;
        auto upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, infoBytes + uvBytes + wordBytes, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        std::uint8_t* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        Check(upload->Map(0, &none, reinterpret_cast<void**>(&mapped)), "Map alpha data");
        std::memcpy(mapped, alphaStaging_.infos.data(), infoBytes);
        std::memcpy(mapped + infoBytes, alphaStaging_.uvs.data(), uvBytes);
        std::memcpy(mapped + infoBytes + uvBytes, alphaStaging_.words.data(), wordBytes);
        upload->Unmap(0, nullptr);
        D3D12_RESOURCE_BARRIER barriers[3]{};
        ID3D12Resource* targets[3] = {alphaInfo_.Get(), alphaUv_.Get(), alphaTexels_.Get()};
        for (unsigned i = 0; i < 3; ++i) {
            barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[i].Transition = {targets[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, alphaState_, D3D12_RESOURCE_STATE_COPY_DEST};
        }
        if (alphaState_ != D3D12_RESOURCE_STATE_COPY_DEST) list_->ResourceBarrier(3, barriers);
        list_->CopyBufferRegion(alphaInfo_.Get(), alphaStaging_.infoStart * 16, upload.Get(), 0, infoBytes);
        list_->CopyBufferRegion(alphaUv_.Get(), alphaStaging_.uvStart * 4, upload.Get(), infoBytes, uvBytes);
        list_->CopyBufferRegion(alphaTexels_.Get(), alphaStaging_.wordStart * 4, upload.Get(), infoBytes + uvBytes, wordBytes);
        for (unsigned i = 0; i < 3; ++i)
            barriers[i].Transition = {targets[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        list_->ResourceBarrier(3, barriers);
        alphaState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        pending_.push_back({std::move(upload), 0});
        alphaStaging_.clear();
    }
    struct Retired {
        ComPtr<ID3D12Resource> resource;
        std::uint64_t value = 0;
    };

    static void Check(HRESULT result, const char* what)
    {
        if (FAILED(result)) {
            char text[160];
            std::snprintf(text, sizeof(text), "%s failed (%08lX)", what, static_cast<unsigned long>(result));
            throw std::runtime_error(text);
        }
    }

    ComPtr<ID3D12Resource> Buffer(D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_STATES state, bool unorderedAccess)
    {
        const D3D12_HEAP_PROPERTIES properties{heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = std::max<UINT64>(bytes, 256);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = unorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> resource;
        Check(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
            IID_PPV_ARGS(resource.GetAddressOf())), "Create buffer");
        return resource;
    }

    // A pose's buffers to the retired list, freed once the GPU is past them (ComPtr's operator& is not an address: no
    // loop over their addresses)
    void RetirePose(PoseSurface& pose)
    {
        if (pose.result) pending_.push_back({std::move(pose.result), 0});
        if (pose.scratch) pending_.push_back({std::move(pose.scratch), 0});
        for (auto& upload : pose.uploads)
            if (upload) pending_.push_back({std::move(upload), 0});
    }

    // A character's pose: its key's bottom level updated in place when the counts match the last build, else built anew
    void BuildPose(const rt_link::GeometryRecord& record, const std::uint8_t* data)
    {
        static_assert(Slots == 3);
        const UINT64 positionBytes = UINT64(record.vertexCount) * 12;
        const UINT64 indexBytes = UINT64(record.triangleCount) * 12;
        auto& pose = poseSurfaces_[record.key];
        const bool refit = pose.result && pose.builtVertices == record.vertexCount && pose.builtTriangles == record.triangleCount;
        if (!refit) {
            RetirePose(pose);
        }
        auto& upload = pose.uploads[currentSlot_];
        if (!upload) upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, positionBytes + indexBytes, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        Check(upload->Map(0, &none, &mapped), "Map pose");
        std::memcpy(mapped, data, positionBytes + indexBytes);
        upload->Unmap(0, nullptr);

        D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
        geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geometry.Triangles.VertexBuffer.StartAddress = upload->GetGPUVirtualAddress();
        geometry.Triangles.VertexBuffer.StrideInBytes = 12;
        geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geometry.Triangles.VertexCount = record.vertexCount;
        geometry.Triangles.IndexBuffer = upload->GetGPUVirtualAddress() + positionBytes;
        geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        geometry.Triangles.IndexCount = record.triangleCount * 3;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        build.Inputs.NumDescs = 1;
        build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        build.Inputs.pGeometryDescs = &geometry;
        if (!refit) {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
            device_->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &prebuild);
            pose.result = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ResultDataMaxSizeInBytes,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true);
            pose.result->SetName(L"Ray tracing bottom level (character)");
            pose.scratch = Buffer(D3D12_HEAP_TYPE_DEFAULT,
                std::max(prebuild.ScratchDataSizeInBytes, prebuild.UpdateScratchDataSizeInBytes), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
            pose.builtVertices = record.vertexCount;
            pose.builtTriangles = record.triangleCount;
        } else {
            build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            build.SourceAccelerationStructureData = pose.result->GetGPUVirtualAddress();
        }
        build.DestAccelerationStructureData = pose.result->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = pose.scratch->GetGPUVirtualAddress();
        list_->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

        // No triangle normals (they follow the pose): such hits get the texture and the ambient, not the lamps
        if (!pose.surface && surfaceCount_ < MaxSurfaces) pose.surface = ++surfaceCount_;
        if (pose.surface && pose.triangles != record.triangleCount) {
            pose.triangles = record.triangleCount;
            pose.texcoords = 0;
            const std::uint32_t surface[]{0, 0, 0, 0};
            StageMaterial((pose.surface - 1) * 16, surface, sizeof(surface));
        }
        Bottom bottom;
        bottom.result = pose.result;
        bottom.dynamic = true;
        bottom.lastPose = payloadSerial_;
        bottom.surface = pose.surface;
        bottom.triangles = record.triangleCount;
        bottom.texcoords = pose.texcoords;
        blas_.insert_or_assign(record.key, std::move(bottom));
    }

    void BuildBottom(const rt_link::GeometryRecord& record, const std::uint8_t* data, bool dynamic, std::uint32_t alphaIndex)
    {
        const UINT64 positionBytes = UINT64(record.vertexCount) * 12;
        const UINT64 indexBytes = UINT64(record.triangleCount) * 12;
        auto upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, positionBytes + indexBytes, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        Check(upload->Map(0, &none, &mapped), "Map geometry");
        std::memcpy(mapped, data, positionBytes + indexBytes);
        upload->Unmap(0, nullptr);

        D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
        geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        // Alpha tested: not opaque, so the trace's ray queries test the mask at each candidate hit
        geometry.Flags = alphaIndex ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geometry.Triangles.VertexBuffer.StartAddress = upload->GetGPUVirtualAddress();
        geometry.Triangles.VertexBuffer.StrideInBytes = 12;
        geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geometry.Triangles.VertexCount = record.vertexCount;
        geometry.Triangles.IndexBuffer = upload->GetGPUVirtualAddress() + positionBytes;
        geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        geometry.Triangles.IndexCount = record.triangleCount * 3;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        build.Inputs.Flags = dynamic ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD :
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        build.Inputs.NumDescs = 1;
        build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        build.Inputs.pGeometryDescs = &geometry;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
        device_->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &prebuild);
        Bottom bottom;
        if (!dynamic && !alphaIndex && record.vertexCount) {
            const auto* positions = reinterpret_cast<const float*>(data);
            for (unsigned axis = 0; axis < 3; ++axis) {
                float low = positions[axis], high = low;
                for (unsigned vertex = 1; vertex < record.vertexCount; ++vertex) {
                    const float value = positions[3 * vertex + axis];
                    low = std::min(low, value);
                    high = std::max(high, value);
                }
                bottom.center[axis] = (high + low) * 0.5f;
                bottom.extent[axis] = (high - low) * 0.5f;
            }
        }
        if (!dynamic && surfaceCount_ < MaxSurfaces) {
            bottom.normalBase = AddNormals(record, data);
            bottom.triangles = record.triangleCount;
            bottom.surface = ++surfaceCount_;
            const std::uint32_t surface[]{bottom.normalBase, 0, 0, 0};
            StageMaterial((bottom.surface - 1) * 16, surface, sizeof(surface));
        }
        bottom.result = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ResultDataMaxSizeInBytes,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true);
        bottom.result->SetName(dynamic ? L"Ray tracing bottom level (character)" : L"Ray tracing bottom level");
        auto scratch = Buffer(D3D12_HEAP_TYPE_DEFAULT, prebuild.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
        build.DestAccelerationStructureData = bottom.result->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
        list_->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

        bottom.dynamic = dynamic;
        bottom.alphaIndex = alphaIndex;
        if (!dynamic) {
            blasBytes_ += prebuild.ResultDataMaxSizeInBytes;
            triangles_ += record.triangleCount;
            ++builds_;
        }
        blas_.emplace(record.key, std::move(bottom));
        pending_.push_back({std::move(upload), 0});
        pending_.push_back({std::move(scratch), 0});
    }

    // Upload and scratch buffers whose builds the GPU has finished
    void Retire()
    {
        const std::uint64_t completed = fence_->GetCompletedValue();
        std::erase_if(retired_, [&](const Retired& retired) { return retired.value <= completed; });
    }

    void WaitFor(std::uint64_t value)
    {
        if (fence_->GetCompletedValue() >= value) return;
        Check(fence_->SetEventOnCompletion(value, event_), "SetEventOnCompletion");
        if (WaitForSingleObject(event_, 10000) != WAIT_OBJECT_0) throw std::runtime_error("The ray tracing builds timed out");
    }

    LogFunction log_ = nullptr;
    ComPtr<ID3D12Device5> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> allocators_[Slots];
    ComPtr<ID3D12GraphicsCommandList4> list_;
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_ = nullptr;
    std::uint64_t value_ = 0;
    std::uint64_t slotValues_[Slots]{};
    unsigned slot_ = 0;

    ComPtr<ID3D12Resource> instances_[Slots];
    void* instanceMaps_[Slots]{};
    ComPtr<ID3D12Resource> tlas_, tlasScratch_;
    bool built_ = false;

    std::unordered_map<std::uint64_t, Bottom> blas_;
    std::vector<Retired> pending_, retired_;
    std::uint32_t epoch_ = 0xffffffffu;
    std::uint64_t blasBytes_ = 0, triangles_ = 0;
    std::uint32_t builds_ = 0;

    unsigned statsPayloads_ = 0, statsBuilt_ = 0;
    double statsMs_ = 0, statsMaxMs_ = 0;
};

} // namespace rt_server
