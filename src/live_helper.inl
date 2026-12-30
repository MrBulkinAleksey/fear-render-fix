// Live helper lifecycle (FSR / DXR / Frame Generation / Neural Rendering IPC).
void LiveFail(const char* stage, const char* reason, long code, const char* message = "")
{
    Log("error stage=fsr-%s reason=%s code=%ld message=\"%s\"", stage, reason ? reason : "unknown", code, message);
    live.failed = true;
    live_server::fsrState.store(2, std::memory_order_relaxed);
    // A copy of the output may wait for a fence value the helper will not signal any more
    if (live.bridge && live.value) live.bridge->SignalFromCpu(live.value);
    live.helper.Stop();
    live.universalHelper.Stop();
}

bool LiveReady(IDirect3DDevice9* device, UINT outputWidth, UINT outputHeight)
{
    if (live.device != device) {
        // A new device: the bridge of the old one is abandoned, its Vulkan device may be gone
        live.bridge = new (std::nothrow) dxvk_bridge::Bridge;
        live.device = device;
        live.value = 0;
        if (!live.bridge || !live.bridge->Init(device)) {
            LiveFail("dxvk", live.bridge ? live.bridge->failure : "allocate", live.bridge ? live.bridge->result : 0);
            return false;
        }
        Log("status stage=fsr-dxvk luid=%08lX:%08lX", static_cast<unsigned long>(live.bridge->luid.HighPart),
            static_cast<unsigned long>(live.bridge->luid.LowPart));
    }
    if (live.universal) {
        if (!live.helperStarted) {
            wchar_t executable[MAX_PATH]{}, pluginsDir[MAX_PATH]{}, logPath[MAX_PATH]{};
            if (!SiblingPath(pluginModule, UniversalHelperExecutable, executable) ||
                GetFileAttributesW(executable) == INVALID_FILE_ATTRIBUTES) {
                LiveFail("helper", "universal-helper-missing", 0);
                return false;
            }
            SiblingPath(pluginModule, L"fsr", pluginsDir);
            SiblingPath(pluginModule, L"FEAR.RenderFix.Helper.log", logPath);
            Log("status stage=universal-helper-start");
            if (!live.universalHelper.Start(executable, pluginsDir, pluginsDir, logPath, live.bridge->luid, 20000)) {
                LiveFail("helper", live.universalHelper.failure, static_cast<long>(live.universalHelper.error),
                    live.universalHelper.Message());
                return false;
            }
            live.helperStarted = true;
            Log("status stage=universal-helper-ready dlss=%u fsr=%u dxr=%u fg=%u msg=\"%s\"",
                live.universalHelper.shared->DLSSAvailable, live.universalHelper.shared->FSRAvailable,
                live.universalHelper.shared->DXRAvailable, live.universalHelper.shared->FrameGenerationAvailable,
                live.universalHelper.Message());
        }
        if (live.bridge->Width() != live.width || live.bridge->Height() != live.height ||
            live.bridge->OutputWidth() != outputWidth || live.bridge->OutputHeight() != outputHeight) {
            auto& shared = *live.universalHelper.shared;
            namespace P = UpscalerProtocol;
            P::Backend backend = P::Backend::FSR;
            if (live.universalBackend == 1 && shared.DLSSAvailable) backend = P::Backend::DLSS;
            else if (live.universalBackend == 2 && shared.FSRAvailable) backend = P::Backend::FSR;
            else if (live.universalBackend == 3) backend = P::Backend::Native;
            else backend = shared.DLSSAvailable ? P::Backend::DLSS : P::Backend::FSR;

            shared.ConfigureBackend = backend;
            shared.Width = live.width;
            shared.Height = live.height;
            shared.OutputWidth = outputWidth;
            shared.OutputHeight = outputHeight;
            shared.MaxWidth = live.width;
            shared.MaxHeight = live.height;
            shared.Flags = P::ConfigureFlags::HighDynamicRange |
                P::ConfigureFlags::OptionalReactive |
                (live.nrEnabled ? P::ConfigureFlags::NeuralRendering : 0u);
            if (live.bridge->IsWine()) {
                shared.Flags |= P::ConfigureFlags::Wine;
                if (live.bridge->PrepareUniversalGameFence(shared, live.universalHelper.ProcessHandle()))
                    shared.Flags |= P::ConfigureFlags::GameFence;
            }
            shared.NeuralRendering = live.nr;
            if (!live.universalHelper.Call(P::Command::Configure, 15000)) {
                LiveFail("configure", live.universalHelper.failure, static_cast<long>(live.universalHelper.error),
                    live.universalHelper.Message());
                return false;
            }
            if (!live.bridge->ImportUniversal(shared, live.width, live.height, outputWidth, outputHeight)) {
                LiveFail("import", live.bridge->failure, live.bridge->result);
                return false;
            }
            live.reset = true;
            live.hasPreviousCamera = false;
            Log("status stage=universal-configured backend=%u width=%u height=%u output=%ux%u nr=%d wine=%d cpu_sync=%d",
                static_cast<unsigned>(backend), live.width, live.height, outputWidth, outputHeight,
                live.nrEnabled ? 1 : 0, live.bridge->IsWine(), live.bridge->WaitOnCpu());
        }
        return true;
    }
    if (!live.helperStarted) {
        wchar_t executable[MAX_PATH];
        if (!SiblingPath(pluginModule, FsrReplayExecutable, executable) || GetFileAttributesW(executable) == INVALID_FILE_ATTRIBUTES) {
            LiveFail("helper", "helper-missing", 0);
            return false;
        }
        Log("status stage=fsr-helper-start");
        if (!live.helper.Start(executable, logFile, live.bridge->luid, 20000, RtSceneMapping())) {
            LiveFail("helper", live.helper.failure, static_cast<long>(live.helper.error), live.helper.Message());
            return false;
        }
        live.helperStarted = true;
        Log("status stage=fsr-helper-ready adapter=\"%s\"", live.helper.Message());
    }
    if (live.bridge->Width() != live.width || live.bridge->Height() != live.height ||
        live.bridge->OutputWidth() != outputWidth || live.bridge->OutputHeight() != outputHeight) {
        if (!live.helper.Collect(2000)) {
            LiveFail("configure", live.helper.failure, static_cast<long>(live.helper.error), live.helper.Message());
            return false;
        }
        auto& shared = *live.helper.shared;
        shared.width = live.width;
        shared.height = live.height;
        shared.outputWidth = outputWidth;
        shared.outputHeight = outputHeight;
        shared.configureFlags = live.bridge->IsWine() ? fsr_link::ConfigureWine : 0u;
        if (live.bridge->PrepareGameFence(shared, live.helper.ProcessHandle()))
            shared.configureFlags |= fsr_link::ConfigureGameFence;
        if (!live.helper.Call(fsr_link::Command::Configure, 10000)) {
            LiveFail("configure", live.helper.failure, static_cast<long>(live.helper.error), live.helper.Message());
            return false;
        }
        if (!live.bridge->Import(shared, live.width, live.height, outputWidth, outputHeight)) {
            LiveFail("import", live.bridge->failure, live.bridge->result);
            return false;
        }
        live.reset = true;
        Log("status stage=fsr-configured width=%u height=%u output=%ux%u wine=%d cpu_sync=%d",
            live.width, live.height, outputWidth, outputHeight, live.bridge->IsWine(), live.bridge->WaitOnCpu());
    }
    return true;
}

// The game copies the whole scene at the end of its opaque pass; lights, glows and reflective objects are still drawn
// over it before the HUD, so FSR waits for the first HUD draw after the copy (or Present)
void LiveBeforeCopy(IDirect3DDevice9* device, IDirect3DSurface9* source, const RECT* sourceRect, IDirect3DSurface9* destination)
{
    if (!ScenePostProcessing() || live.evaluated || live.sceneCopied || !source || !LiveBackBuffer(device) || source != live.backBuffer ||
        destination == source || sourceRect) return;
    D3DSURFACE_DESC desc{};
    if (!destination || FAILED(IDirect3DSurface9_GetDesc(destination, &desc)) || desc.Width < live.width || desc.Height < live.height) return;
    live.sceneCopied = true;
}

IDirect3DTexture9* CopyNativeColor(IDirect3DDevice9* device, IDirect3DSurface9* source);
void LiveEvaluate(IDirect3DDevice9* device, IDirect3DSurface9* source, IDirect3DTexture9* nativeColor,
    FrameDiffuse& diffuse, bool diffuseOnly);
void ApplyEffects(IDirect3DDevice9* device, IDirect3DSurface9* source);
void ApplyEffectsAfterUpscale(IDirect3DDevice9* device, IDirect3DSurface9* source);

// The scene is finished. FSR writes its output or CAS sharpens the original scene in place before the HUD.
void LiveSceneEnd(IDirect3DDevice9* device)
{
    live.sceneCopied = false;
    IDirect3DSurface9* source = live.backBuffer;
    const bool liveActive = LiveActive();
    auto* nativeColor = liveActive && live.packedDepth && live.cameraSeen &&
        (rtBounce || rtReflections || rtView == 4 || rtView == 5) ? CopyNativeColor(device, source) : nullptr;
    // While the effects run they take the place of our indirect light and ambient occlusion
    const bool takeOver = EffectsTakeOver();
    const bool bounce = indirectLightEnabled, occlusion = occlusionEnabled;
    if (takeOver) indirectLightEnabled = occlusionEnabled = false;
    cas.reflectionHealthy = false;
    FrameDiffuse diffuse;
    if (liveActive && rtView != 3 && ((indirectLightEnabled && rtBounce) || (occlusionEnabled && rtAmbientOcclusion)))
        LiveEvaluate(device, source, nativeColor, diffuse, true);
    ApplySceneLighting(device, source, diffuse);
    indirectLightEnabled = bounce;
    occlusionEnabled = occlusion;
    ApplyEffects(device, source);
    if (LiveActive()) LiveEvaluate(device, source, nativeColor, diffuse, false);
    else live.evaluated = true;
    if (!LiveWroteOutput() && casStrength > 0.0f) ApplySceneFilter(device, source);
    ApplyEffectsAfterUpscale(device, source);
    ScaleAfterCopy(device, source);
}

// Full-screen post-processing (such as Slow-Mo blur/desaturation) draws into the back buffer with depth disabled
// while sampling a render-target texture (the copied scene or a blur buffer). HUD draws only sample regular UI textures.
bool SamplesRenderTarget(IDirect3DDevice9* device)
{
    std::uint16_t mask = 0;
    IDirect3DPixelShader9* pixel = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetPixelShader(device, &pixel)) && pixel) {
        mask = LookupShader(pixel).usedSamplers;
        if (!mask) mask = 1u;
    } else {
        for (DWORD stage = 0; stage < 4; ++stage) {
            DWORD colorOp = D3DTOP_DISABLE;
            if (FAILED(IDirect3DDevice9_GetTextureStageState(device, stage, D3DTSS_COLOROP, &colorOp)) ||
                colorOp == D3DTOP_DISABLE) break;
            mask |= std::uint16_t(1u << stage);
        }
    }
    for (DWORD slot = 0; slot < 16 && mask; ++slot, mask >>= 1) {
        if (!(mask & 1u)) continue;
        IDirect3DBaseTexture9* base = nullptr;
        if (FAILED(IDirect3DDevice9_GetTexture(device, slot, &base)) || !base) continue;
        bool isRt = false;
        if (IDirect3DBaseTexture9_GetType(base) == D3DRTYPE_TEXTURE) {
            D3DSURFACE_DESC desc{};
            if (SUCCEEDED(IDirect3DTexture9_GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(base), 0, &desc)) &&
                (desc.Usage & D3DUSAGE_RENDERTARGET)) {
                isRt = true;
            }
        }
        IDirect3DBaseTexture9_Release(base);
        if (isRt) return true;
    }
    return false;
}

// A draw that starts the HUD: into the back buffer, without depth, in screen space or with a parallel projection
bool HudStarts(IDirect3DDevice9* device)
{
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return false;
    const bool backBuffer = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    if (!backBuffer) return false;
    bool hud = false;
    DWORD depth = 0;
    if (SUCCEEDED(IDirect3DDevice9_GetRenderState(device, D3DRS_ZENABLE, &depth)) && !depth) {
        // Keep a late translucent sky draw before FSR even when it tests no depth.
        if (cloudsEnabled && cloudCoverage > 0.0f && cloudOpacity > 0.0f) {
            IDirect3DPixelShader9* pixel = nullptr;
            if (SUCCEEDED(IDirect3DDevice9_GetPixelShader(device, &pixel)) && pixel &&
                shader_bytecode::IsSkyMaterial(LookupShader(pixel))) return false;
        }
        hud = true;
    } else {
        IDirect3DVertexShader9* vertexShader = nullptr;
        if (FAILED(IDirect3DDevice9_GetVertexShader(device, &vertexShader))) return false;
        if (vertexShader) {
            const auto& vertex = LookupShader(vertexShader);
            float clip[4][4]{};
            hud = vertex.objectToClip >= 0 &&
                SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertex.objectToClip, &clip[0][0], 4)) &&
                clip[3][0] == 0.0f && clip[3][1] == 0.0f && clip[3][2] == 0.0f;
        } else {
            DWORD fvf = 0;
            D3DMATRIX projection{};
            if (SUCCEEDED(IDirect3DDevice9_GetFVF(device, &fvf)) && (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW)
                hud = true;
            else
                hud = SUCCEEDED(IDirect3DDevice9_GetTransform(device, D3DTS_PROJECTION, &projection)) &&
                    (projection.m[3][3] != 0.0f || projection.m[2][3] == 0.0f);
        }
    }
    return hud && !SamplesRenderTarget(device);
}



// Before every draw: the first HUD draw after the scene's copy ends the scene
void LiveBeforeDraw(IDirect3DDevice9* device)
{
    if (!live.sceneCopied || live.evaluated || !ScenePostProcessing() || !HudStarts(device)) return;
    UnbindMotion(device);
    if (LiveActive()) {
        std::uint64_t hash = 0;
        IDirect3DVertexShader9* vertexShader = nullptr;
        if (SUCCEEDED(IDirect3DDevice9_GetVertexShader(device, &vertexShader)) && vertexShader) hash = LookupShader(vertexShader).hash;
        DescribeDraw(device, hash, live.sceneEndShaders, "fsr-scene-end");
    }
    LiveSceneEnd(device);
}

// At Present, when no HUD draw came after the scene's copy
void LiveBeforePresent(IDirect3DDevice9* device)
{
    if (live.sceneCopied && !live.evaluated && ScenePostProcessing()) LiveSceneEnd(device);
}

// gbuffer-probe: the G-buffer at the asked render pixels, read back once (a copy of each target, not for every frame)
void ProbeGBuffer(IDirect3DDevice9* device)
{
    if (!live_server::gbufferProbeRequest.exchange(false, std::memory_order_acquire)) return;
    auto& g = gbufferTargets;
    if (g.device != device || !g.written) {
        Log("status stage=gbuffer-probe result=no-gbuffer written=%d specular=%d", g.written, g.specularWritten);
        return;
    }
    std::array<std::array<DWORD, 4>, 8> texels{};
    std::array<bool, 4> read{};
    IDirect3DSurface9* ambientSurface = nullptr;
    if (auto* ambient = RtAmbientOnlyToApply(g.width, g.height)) IDirect3DTexture9_GetSurfaceLevel(ambient, 0, &ambientSurface);
    for (unsigned target = 0; target < read.size(); ++target) {
        auto* surface = target < 3 ? g.surfaces[target] : ambientSurface;
        if (!surface) continue;
        D3DSURFACE_DESC desc{};
        IDirect3DSurface9* copy = nullptr;
        if (FAILED(IDirect3DSurface9_GetDesc(surface, &desc)) ||
            FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(device, desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &copy, nullptr)))
            continue;
        D3DLOCKED_RECT locked{};
        if (SUCCEEDED(original.GetRenderTargetData(device, surface, copy)) &&
            SUCCEEDED(IDirect3DSurface9_LockRect(copy, &locked, nullptr, D3DLOCK_READONLY))) {
            for (unsigned i = 0; i < texels.size(); ++i) {
                const auto point = live_server::gbufferProbePoints[i].load(std::memory_order_relaxed);
                if (!point) continue;
                const UINT x = std::min(UINT(point >> 32) - 1, desc.Width - 1), y = std::min(UINT(point & 0xffffffffu) - 1, desc.Height - 1);
                texels[i][target] = reinterpret_cast<const DWORD*>(static_cast<const char*>(locked.pBits) + std::size_t(y) * locked.Pitch)[x];
            }
            IDirect3DSurface9_UnlockRect(copy);
            read[target] = true;
        }
        IDirect3DSurface9_Release(copy);
    }
    if (ambientSurface) IDirect3DSurface9_Release(ambientSurface);
    for (unsigned i = 0; i < texels.size(); ++i) {
        const auto point = live_server::gbufferProbePoints[i].load(std::memory_order_relaxed);
        if (!point) continue;
        const DWORD specular = texels[i][2];
        const float gloss = float(specular >> 24) / 255.0f;
        // scene_radiance.hlsli MaterialRoughness, from the gloss and the specular's level (linear)
        float level = float(std::max({(specular >> 16) & 255u, (specular >> 8) & 255u, specular & 255u})) / 255.0f;
        if (g.specularSrgb) level = level <= 0.04045f ? level / 12.92f : std::pow((level + 0.055f) / 1.055f, 2.4f);
        const float roughness = std::max(0.94f + (0.10f - 0.94f) * gloss, 0.94f + (0.10f - 0.94f) * std::clamp(level * 2, 0.0f, 1.0f));
        Log("status stage=gbuffer-probe x=%u y=%u normal=%08lX albedo=%08lX specular=%08lX read=%d%d%d specular_srgb=%d gloss=%.3f "
            "roughness=%.3f full_res=%d blur=%.2f pre_light=%08lX pre_light_read=%d", unsigned(point >> 32) - 1, unsigned(point & 0xffffffffu) - 1,
            static_cast<unsigned long>(texels[i][0]), static_cast<unsigned long>(texels[i][1]), static_cast<unsigned long>(specular),
            read[0], read[1], read[2], g.specularSrgb, gloss, roughness, roughness < ReflectionFullRoughness(), screenReflectionBlur,
            static_cast<unsigned long>(texels[i][3]), read[3]);
    }
}

void LiveEvaluate(IDirect3DDevice9* device, IDirect3DSurface9* source, IDirect3DTexture9* nativeColor,
    FrameDiffuse& diffuse, bool diffuseOnly)
{
    if (!diffuseOnly) {
        live.evaluated = true;
        ProbeGBuffer(device);
    }
    if (!live.packedDepth || !live.cameraSeen) {
        if (!diffuseOnly) ++(live.packedDepth ? live.noCamera : live.noDepth);
        live.reset = true;
        return;
    }

    LARGE_INTEGER start{};
    QueryPerformanceCounter(&start);
    // Upscaling: FSR writes the real back buffer, the game's is the stand-in it rendered into
    const bool scaled = scale.active && device == scale.device && source == scale.standIn;
    const UINT outputWidth = scaled ? scale.outputWidth : live.width;
    const UINT outputHeight = scaled ? scale.outputHeight : live.height;
    if (!LiveReady(device, outputWidth, outputHeight)) return;

    if (live.universal) {
        if (diffuseOnly) return;
        fsr_live::Camera camera{};
        try {
            camera = fsr_live::RecoverCamera(live.camera);
        } catch (const std::exception&) {
            return;
        }
        const double clipScale = double(live.clipDepthScale) / (256.0 * 65536.0);
        if (!std::isfinite(clipScale) || clipScale <= 0) return;

        const bool reset = live.reset || !live.hasPreviousCamera || !fsr_live::SameProjection(camera, live.previousCamera);
        const fsr_live::Matrix reproject = reset ? fsr_live::Matrix{} :
            fsr_live::Multiply(live.previousCamera.viewProjection, fsr_live::Inverse(camera.viewProjection));
        IDirect3DTexture9* objectMotion = motion.written && motion.texture && motion.width == live.width && motion.height == live.height
            ? motion.texture : nullptr;

        if (!sikkmodPass.Decode(device, source, live.packedDepth, objectMotion, reproject,
                static_cast<float>(camera.zFromW), static_cast<float>(camera.zIntercept), static_cast<float>(clipScale),
                !reset, live.width, live.height, outputWidth, outputHeight))
            return;

        live.bridge->Flush();
        const std::uint64_t value = live.value + 1;
        if (!live.bridge->SubmitUniversalFrame(sikkmodPass.colorF16, sikkmodPass.depthR32, sikkmodPass.motionRG16,
                sikkmodPass.outputF16, value)) {
            LiveFail("universal-submit", live.bridge->failure, live.bridge->result);
            return;
        }
        live.value = value;

        auto& shared = *live.universalHelper.shared;
        const double sinceLast = live.lastEvaluate.QuadPart && live.frequency.QuadPart
            ? double(start.QuadPart - live.lastEvaluate.QuadPart) * 1000.0 / double(live.frequency.QuadPart) : 0.0;
        live.lastEvaluate = start;
        shared.WaitValue = value;
        shared.SignalValue = value;
        shared.RenderWidth = live.width;
        shared.RenderHeight = live.height;
        shared.JitterX = live.jitterPixels[0];
        shared.JitterY = live.jitterPixels[1];
        shared.MotionScaleX = static_cast<float>(live.width);
        shared.MotionScaleY = static_cast<float>(live.height);
        shared.CameraNear = static_cast<float>(camera.nearPlane);
        shared.CameraFar = static_cast<float>(camera.farPlane > 0 ? camera.farPlane : 10000.0);
        shared.CameraFovY = static_cast<float>(camera.verticalFov);
        shared.FrameTimeMs = (sinceLast > 0 && sinceLast <= 250) ? static_cast<float>(sinceLast) : (1000.0f / 60.0f);
        shared.Sharpness = live.sharpness;
        shared.Reset = reset ? 1u : 0u;
        shared.FrameId = ++live.frameId;
        shared.HasReactive = 0;
        shared.HudLess = 0;
        shared.NeuralRendering = live.nr;
        if (!live.universalHelper.Call(UpscalerProtocol::Command::Evaluate, 10000)) {
            LiveFail("universal-evaluate", live.universalHelper.failure, static_cast<long>(live.universalHelper.error),
                live.universalHelper.Message());
            return;
        }
        if (live.bridge->WaitOnCpu() && !live.bridge->FinishOutput()) {
            live.reset = true;
            return;
        }
        IDirect3DSurface9* target = source;
        if (scaled && (FAILED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &target)) || !target)) return;
        sikkmodPass.Encode(device, target, outputWidth, outputHeight);
        if (scaled) IDirect3DSurface9_Release(target);
        live.previousCamera = camera;
        live.hasPreviousCamera = true;
        live.reset = false;
        live.wroteOutput = true;
        ++live.evaluatedFrames;
        return;
    }
    // The helper took the request before; it answers once its GPU work for it is queued
    if (!live.helper.Collect(2000)) {
        LiveFail("evaluate", live.helper.failure, static_cast<long>(live.helper.error), live.helper.Message());
        return;
    }

    // The helper is between requests: the scene's mapping is the game's to write
    if (!diffuse.payloadWritten) {
        PropDepthStep(device);
        RtWritePayload();
        diffuse.payloadWritten = true;
    }
    const std::uint64_t value = live.value + 1;
    IDirect3DSurface9* target = diffuseOnly ? nullptr : source;
    if (target && scaled && (FAILED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &target)) || !target)) return;
    // The motion target holds this frame's objects only once a depth-pass draw wrote it
    IDirect3DTexture9* objectMotion = !diffuseOnly && motion.written && motion.texture && motion.width == live.width &&
        motion.height == live.height ? motion.texture : nullptr;
    IDirect3DTexture9* rtOcclusion = diffuseOnly && occlusionEnabled ? RtOcclusionForFrame(device) : nullptr;
    IDirect3DTexture9* rtBounced = diffuseOnly && indirectLightEnabled ? RtBounceForFrame(device) : nullptr;
    if (diffuseOnly && !rtOcclusion && !rtBounced) return;
    IDirect3DTexture9* rtReflection = diffuseOnly ? nullptr : RtReflectionForFrame(device);
    IDirect3DTexture9* rtShadows = diffuseOnly ? nullptr : RtShadowsForFrame(device);
    auto* reflectionNormals = !diffuseOnly && (rtReflection || rtView == 5) && gbufferTargets.specularWritten ? gbufferTargets.textures[0] : nullptr;
    auto* reflectionSpecular = reflectionNormals ? gbufferTargets.textures[2] : nullptr;
    auto* reflectionSource = !diffuseOnly && (rtReflection || rtView == 5) && cas.reflectionHealthy ? cas.input : nullptr;
    auto* ambientSource = rtBounced || (!diffuseOnly && rtView == 4 && !diffuse.bounce)
        ? RtAmbientOnlyToApply(live.width, live.height) : nullptr;
    bool generate = target && scaled && !rtView && (rtEffects & 256);
    if (generate) {
        D3DSURFACE_DESC desc{};
        generate = SUCCEEDED(IDirect3DSurface9_GetDesc(target, &desc));
        for (auto** buffer : {&scale.generated, &scale.savedFrame})
            if (generate && !*buffer) generate = SUCCEEDED(IDirect3DDevice9_CreateRenderTarget(device, outputWidth,
                outputHeight, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE, buffer, nullptr));
    }
    live.bridge->Flush();
    const bool submitted = live.bridge->SubmitFrame(source, SceneDepth(), objectMotion, target, value,
        {rtOcclusion, rtBounced, rtReflection, rtShadows}, reflectionNormals, nativeColor, reflectionSpecular, reflectionSource,
        ambientSource, generate ? scale.generated : nullptr);
    if (!diffuseOnly) RtCopied(submitted && rtReflection, submitted && rtShadows);
    if (target && scaled) IDirect3DSurface9_Release(target);
    if (!submitted) {
        static unsigned reported = 0;
        if (reported++ < 5) Log("error stage=fsr-submit reason=%s code=%d", live.bridge->failure, live.bridge->result);
        live.reset = true;
        return;
    }
    live.value = value;

    auto& shared = *live.helper.shared;
    shared.fenceValue = value;
    shared.camera = live.camera;
    shared.camera.clipDepthScale = live.clipDepthScale;
    const double sinceLast = live.lastEvaluate.QuadPart && live.frequency.QuadPart
        ? double(start.QuadPart - live.lastEvaluate.QuadPart) * 1000.0 / double(live.frequency.QuadPart) : 0.0;
    if (!diffuseOnly) live.lastEvaluate = start;
    if (sinceLast <= 0 || sinceLast > 250) live.reset = true;
    shared.frameTimeMs = sinceLast > 0 && sinceLast <= 250 ? static_cast<float>(sinceLast) : 1000.0f / 60;
    shared.reset = live.reset;
    shared.sharpness = live.sharpness;
    shared.jitterX = live.jitterPixels[0];
    shared.jitterY = live.jitterPixels[1];
    shared.objectMotion = objectMotion != nullptr;
    shared.reflectionFullRoughness = ReflectionFullRoughness();
    shared.reflectionReactive = reflectionReactive;
    shared.bounceEmissive = rtBounceEmissive;
    shared.ambientScale = rtAmbientScale;
    shared.quality = rtQuality;
    shared.effects = rtEffects & (generate ? ~0u : ~256u);
    shared.budgetMs = rtBudget;
    shared.sky[0] = 4200.0f + rtSkySeconds * 35.0f;
    shared.sky[1] = cloudCoverage;
    shared.sky[2] = skyCloudsDrawnThisFrame ? cloudOpacity : 0.0f;
    shared.sky[3] = 0.53f + rtSkySeconds * 0.0015f;
    shared.rtView = (!diffuseOnly && rtEnabled ? rtView : 0) | (rtOcclusion ? fsr_link::RtOcclusionForGame : 0) |
        (rtBounced ? fsr_link::RtBounceForGame : 0) | (rtReflection ? fsr_link::RtReflectionForGame : 0) |
        (rtShadows ? fsr_link::RtLampShadowsForGame : 0) | (rtLampLight ? fsr_link::RtLampLight : 0) |
        (reflectionNormals ? fsr_link::RtReflectionNormals : 0) |
        (reflectionNormals && gbufferTargets.specularSrgb ? fsr_link::RtReflectionNormalsSrgb : 0) |
        (nativeColor ? fsr_link::RtNativeColor : 0) | (reflectionSource ? fsr_link::RtReflectionSource : 0) |
        (ambientSource ? fsr_link::RtAmbientColor : 0) | (rtFastReflections ? fsr_link::RtFastReflections : 0) |
        (rtSkip << fsr_link::RtSkipShift);
    if (!diffuseOnly && (((rtView == 1 || rtView == 2) && diffuse.occlusion) || (rtView == 4 && diffuse.bounce)))
        shared.rtView |= fsr_link::RtDiffuseViewReady;
    if (diffuseOnly) {
        if (!live.helper.Call(fsr_link::Command::TraceDiffuse, 2000)) {
            LiveFail("trace-diffuse", live.helper.failure, static_cast<long>(live.helper.error), live.helper.Message());
        } else {
            if (live.bridge->WaitOnCpu()) live.bridge->FinishOutput();
            if (shared.diffuseReady) {
                diffuse.occlusion = rtOcclusion;
                diffuse.bounce = rtBounced;
                static bool reported = false;
                if (!reported) {
                    Log("status stage=rt-current-diffuse bounce=%d occlusion=%d", rtBounced != nullptr, rtOcclusion != nullptr);
                    reported = true;
                }
            }
        }
        LARGE_INTEGER end{};
        QueryPerformanceCounter(&end);
        if (live.frequency.QuadPart) diffuse.cpuMs = double(end.QuadPart - start.QuadPart) * 1000.0 / double(live.frequency.QuadPart);
        return;
    }
    if (generate || live.bridge->WaitOnCpu()) {
        if (!live.helper.Call(fsr_link::Command::Evaluate, 10000)) {
            LiveFail("evaluate", live.helper.failure, static_cast<long>(live.helper.error), live.helper.Message());
            return;
        }
        if (live.bridge->WaitOnCpu() && !live.bridge->FinishOutput()) {
            static unsigned reported = 0;
            if (reported++ < 5) Log("error stage=fsr-output reason=%s code=%d", live.bridge->failure, live.bridge->result);
            live.reset = true;
            return;
        }
    } else if (!live.helper.Post(fsr_link::Command::Evaluate)) {
        LiveFail("evaluate", live.helper.failure, static_cast<long>(live.helper.error));
        return;
    }
    live.reset = false;
    scale.intermediateReady = generate && shared.generated;
    live.wroteOutput = true;
    ++live.evaluatedFrames;

    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    const double ms = live.frequency.QuadPart ? double(end.QuadPart - start.QuadPart) * 1000.0 / double(live.frequency.QuadPart) : 0.0;
    const double frameMs = ms + diffuse.cpuMs;
    live.cpuMs += frameMs;
    live.cpuMaxMs = std::max(live.cpuMaxMs, frameMs);
}

// Once a frame at Present, before the next frame starts
void LiveEndFrame(bool togglePressed)
{
    FinishPick();
    if (live_server::detailPickRequest.exchange(false, std::memory_order_relaxed)) pickFrame = true;
    if (live_server::skyProbeRequest.exchange(false, std::memory_order_relaxed)) skyProbeFrame = true;
    skyProbeRemaining = 0;
    skyCloudSkipWindow = 0;
    backbufferDrawsThisFrame = 0;
    skyCloudsDrawnThisFrame = false;
    int requested = live_server::fsrRequest.exchange(-1, std::memory_order_relaxed);
    if (togglePressed) requested = live.enabled ? 0 : 1;
    if (requested >= 0 && bool(requested) != live.enabled) {
        live.enabled = requested != 0;
        live.reset = true;
        Log("status stage=fsr-%s%s", live.enabled ? "on" : "off", live.failed ? " failed=1" : "");
    }
    if (!live.failed) live_server::fsrState.store(live.enabled ? 1 : 0, std::memory_order_relaxed);

    ReleaseLiveDepth();
    if (LiveActive()) {
        ++live.frames;
        if (!live.evaluated) {
            ++live.noCopy;
            live.reset = true;
        }
        if (live.frames >= 600) {
            Log("status stage=fsr-stats frames=%u evaluated=%u no_scene_copy=%u no_depth=%u no_camera=%u game_cpu_ms=%.3f "
                "game_cpu_max_ms=%.3f jittered_draws=%u unjittered_draws=%u after_copy_depth_draws=%u "
                "object_motion_draws=%u object_motion_matched=%u object_motion_skipped=%u",
                live.frames, live.evaluatedFrames, live.noCopy, live.noDepth, live.noCamera,
                live.evaluatedFrames ? live.cpuMs / live.evaluatedFrames : 0.0, live.cpuMaxMs, live.jitteredDraws, live.unjitteredDraws,
                live.afterCopyDraws, motion.draws, motion.matched, motion.skipped);
            motion.draws = motion.matched = motion.skipped = 0;
            live.frames = live.evaluatedFrames = live.noCopy = live.noDepth = live.noCamera = 0;
            live.jitteredDraws = live.unjitteredDraws = live.afterCopyDraws = 0;
            live.cpuMs = live.cpuMaxMs = 0.0;
        }
    }
    if (live.cameraSeen) {
        try {
            const double fov = fsr_live::RecoverCamera(live.camera).verticalFov * 57.29577951308232;
            detailZoomFade = detail_texture::Smoothstep(35.0f, 50.0f, float(fov));
        } catch (const std::runtime_error&) {
        }
    }
    // A frame without the indirect light breaks its history's chain of cameras
    if (!indirectAppliedThisFrame) indirectPreviousValid = false;
    indirectAppliedThisFrame = false;
    if (LiveActive() && motion.enabled) motion.history.EndFrame();
    else motion.history.Clear();
    motion.cleared = motion.written = false;
    gbufferTargets.cleared = gbufferTargets.written = false;
    gbufferTargets.specularWritten = false;
    rtAmbientOnlyCopied = false;
    gbufferTargets.skinnedDraws = 0;
    if (!live.wroteOutput) RtCopied(false, false);
    rtFrameLights.clear();
    rtFrameParticles.clear();
    live.evaluated = false;
    live.sceneCopied = false;
    live.sceneDepthFresh = false;
    live.previousWroteOutput = live.wroteOutput;
    live.wroteOutput = false;
    live.jitter = false;
    live.cameraSeen = false;
    live.backBuffer = nullptr;
    live.width = live.height = 0;
    live.backBufferChecked = false;
}
