// Live helper lifecycle (FSR / DXR / Frame Generation / Neural Rendering IPC).
bool EnsureUniversalRtScene();
bool UniversalRtRequested();
void RtWriteUniversalPacket(const fsr_live::Camera& camera, bool reset, bool hasDiffuseGuide, bool hasReflectionTarget, double frameMs);
IDirect3DTexture9* RtReflectionTargetForFrame(IDirect3DDevice9* device, bool wanted, UINT width, UINT height);

void LiveFail(const char* stage, const char* reason, long code, const char* message = "")
{
    Log("error stage=fsr-%s reason=%s code=%ld message=\"%s\"", stage, reason ? reason : "unknown", code, message);
    live.failed = true;
    live_server::fsrState.store(2, std::memory_order_relaxed);
    // A copy of the output may wait for a fence value the helper will not signal any more
    if (live.bridge && live.value) live.bridge->SignalFromCpu(live.value);
    live.universalHelper.Stop();
}

bool helperConfiguredNr = false;
bool helperDynamicInput = false, dynamicAvailable = false, requestedDynamic = false;
rt_scene::SceneBudget sceneBudget;
rt_scene::InputScale inputScale;
bool helperAttemptedNr = false;
bool helperConfiguredFg = false;
bool helperAttemptedFg = false;
bool liveHudLessSaved = false;

void ApplyLiveNrRequests()
{
    const int nrReq = live_server::nrRequest.exchange(-1, std::memory_order_relaxed);
    if (nrReq >= 0) {
        live.nrEnabled = nrReq != 0;
        if (live.nrEnabled != helperConfiguredNr) helperAttemptedNr = false;
        Log("status stage=nr-live enabled=%d", live.nrEnabled ? 1 : 0);
    }
    const int fgReq = live_server::fgRequest.exchange(-1, std::memory_order_relaxed);
    if (fgReq >= 0) {
        live.fgEnabled = fgReq != 0;
        if (live.fgEnabled != helperConfiguredFg) helperAttemptedFg = false;
        Log("status stage=fg-live enabled=%d", live.fgEnabled ? 1 : 0);
    }
    const int passes = live_server::nrPassesRequest.exchange(-1, std::memory_order_relaxed);
    if (passes >= 1 && passes <= 4) {
        live.nr.Passes = static_cast<std::uint32_t>(passes);
        Log("status stage=nr-live passes=%d", passes);
    }
    const int style = live_server::nrStyleRequest.exchange(-1, std::memory_order_relaxed);
    if (style >= 0 && style <= 2) {
        live.nr.Style = style;
        Log("status stage=nr-live style=%d", style);
    }
    const int intensity = live_server::nrIntensityMilli.exchange(-1, std::memory_order_relaxed);
    if (intensity >= 0) {
        live.nr.Intensity = float(intensity) / 1000.0f;
        Log("status stage=nr-live intensity=%.3f", live.nr.Intensity);
    }
    const int interleave = live_server::nrInterleaveRequest.exchange(-1, std::memory_order_relaxed);
    if (interleave >= 0) {
        live.nr.Interleave = interleave ? 1u : 0u;
        Log("status stage=nr-live interleave=%d", interleave ? 1 : 0);
    }
    const int halo = live_server::nrHaloMilli.exchange(-1, std::memory_order_relaxed);
    if (halo >= 0) {
        live.nr.HaloGuard = float(halo) / 1000.0f;
        Log("status stage=nr-live halo=%.3f", live.nr.HaloGuard);
    }
}

bool LiveReady(IDirect3DDevice9* device, UINT outputWidth, UINT outputHeight)
{
    ApplyLiveNrRequests();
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
    const UINT capacityW=scale.active ? scale.renderWidth : live.width;
    const UINT capacityH=scale.active ? scale.renderHeight : live.height;
    const bool wantDynamic=(rtEffects & 128u)!=0;
    const bool needNrReconfigure = (live.nrEnabled != helperConfiguredNr) && !helperAttemptedNr;
    const bool needFgReconfigure = (live.fgEnabled != helperConfiguredFg) && !helperAttemptedFg;
    if (live.bridge->Width() != capacityW || live.bridge->Height() != capacityH ||
        live.bridge->OutputWidth() != outputWidth || live.bridge->OutputHeight() != outputHeight ||
        needNrReconfigure || needFgReconfigure || requestedDynamic!=wantDynamic) {
        auto& shared = *live.universalHelper.shared;
        namespace P = UpscalerProtocol;
        P::Backend backend = P::Backend::FSR;
        if (live.universalBackend == 1 && shared.DLSSAvailable) backend = P::Backend::DLSS;
        else if (live.universalBackend == 2 && shared.FSRAvailable) backend = P::Backend::FSR;
        else if (live.universalBackend == 3) backend = P::Backend::Native;
        else backend = shared.DLSSAvailable ? P::Backend::DLSS : P::Backend::FSR;

        const bool wantDxr = shared.DXRAvailable != 0 && UniversalRtRequested() && EnsureUniversalRtScene();
        const bool wantFg = live.fgEnabled && shared.FrameGenerationAvailable != 0;
        dynamicAvailable=backend==P::Backend::FSR && dynamicScene.available &&
            !dynamicScene.failed && (scale.active ? scale.device==device : !wantDxr);
        requestedDynamic = wantDynamic;
        helperDynamicInput = wantDynamic && dynamicAvailable;
        shared.ConfigureBackend = backend;
        shared.Width = capacityW;
        shared.Height = capacityH;
        shared.OutputWidth = outputWidth;
        shared.OutputHeight = outputHeight;
        shared.MaxWidth = capacityW;
        shared.MaxHeight = capacityH;
        shared.Flags = P::ConfigureFlags::HighDynamicRange |
            (helperDynamicInput ? P::ConfigureFlags::DynamicResolution : 0u) |
            P::ConfigureFlags::OptionalReactive | P::ConfigureFlags::PackedSurfaceGuides |
            (rtEnhancedInputs ? P::ConfigureFlags::EnhancedInputs | P::ConfigureFlags::ColorReactivity : 0u) |
            (rtEnhancedInputs && rtMotionRepair ? P::ConfigureFlags::MotionRepair : 0u) |
            (live.nrEnabled ? P::ConfigureFlags::NeuralRendering : 0u) |
            (wantFg ? (P::ConfigureFlags::FrameGeneration | P::ConfigureFlags::EightBitFrames) : 0u);
        if (wantDxr) {
            shared.Flags |= P::ConfigureFlags::RayTracingReflections |
                P::ConfigureFlags::RayTracingDiffuse |
                P::ConfigureFlags::OmitMaterial |
                P::ConfigureFlags::OmitPreFog;
        }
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
        if (!live.bridge->ImportUniversal(shared, capacityW, capacityH, outputWidth, outputHeight)) {
            LiveFail("import", live.bridge->failure, live.bridge->result);
            return false;
        }
        live.reset = true;
        live.hasPreviousCamera = false;
        helperDynamicInput = helperDynamicInput && (shared.Flags & P::ConfigureFlags::DynamicResolution);
        helperConfiguredNr = (shared.Flags & P::ConfigureFlags::NeuralRendering) != 0;
        helperAttemptedNr = true;
        helperConfiguredFg = (shared.Flags & P::ConfigureFlags::FrameGeneration) != 0;
        helperAttemptedFg = true;
        Log("status stage=universal-configured backend=%u width=%u height=%u output=%ux%u nr=%d nr_active=%d fg=%d fg_active=%d dxr=%d rt_imported=%d wine=%d cpu_sync=%d",
            static_cast<unsigned>(backend), capacityW, capacityH, outputWidth, outputHeight,
            live.nrEnabled ? 1 : 0, helperConfiguredNr ? 1 : 0, live.fgEnabled ? 1 : 0, helperConfiguredFg ? 1 : 0,
            wantDxr ? 1 : 0, live.bridge->HasUniversalRt() ? 1 : 0,
            live.bridge->IsWine(), live.bridge->WaitOnCpu());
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

void LiveEvaluate(IDirect3DDevice9* device, IDirect3DSurface9* source);

// The scene is finished. The helper writes its output or CAS sharpens the original scene in place before the HUD.
void LiveSceneEnd(IDirect3DDevice9* device)
{
    live.sceneCopied = false;
    IDirect3DSurface9* source = live.backBuffer;
    cas.reflectionHealthy = false;
    FrameDiffuse diffuse{};
    ApplySceneLighting(device, source, diffuse);
    if (LiveActive()) LiveEvaluate(device, source);
    else live.evaluated = true;
    if (!LiveWroteOutput() && casStrength > 0.0f) ApplySceneFilter(device, source);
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

void LiveEvaluate(IDirect3DDevice9* device, IDirect3DSurface9* source)
{
    dynamicScene.Finish();
    live.evaluated = true;
    // Keep a discontinuity pending on every early return, including failed
    // camera recovery, decoding, submission or acquisition of the output.
    const bool pendingReset = live.reset;
    live.reset = true;
    ProbeGBuffer(device);
    if (!live.packedDepth || !live.cameraSeen) {
        ++(live.packedDepth ? live.noCamera : live.noDepth);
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

    fsr_live::Camera camera{};
    try {
        camera = fsr_live::RecoverCamera(live.camera);
    } catch (const std::exception&) {
        return;
    }
    const double clipScale = double(live.clipDepthScale) / (256.0 * 65536.0);
    if (!std::isfinite(clipScale) || clipScale <= 0) return;

    const double sinceLast = live.lastEvaluate.QuadPart && live.frequency.QuadPart
        ? double(start.QuadPart - live.lastEvaluate.QuadPart) * 1000.0 / double(live.frequency.QuadPart) : 0.0;
    const auto timing = RenderScene::ResolveTemporalTiming(float(sinceLast),
        pendingReset || !live.hasPreviousCamera || !fsr_live::CanReproject(camera, live.previousCamera));
    // With no larger swap chain the legacy path can only shrink FSR's
    // input. Never repack DXR guides or lower quality on CPU time alone.
    const bool packOnly=helperDynamicInput && !scale.active && !live.bridge->HasUniversalRt() &&
        dynamicScene.available && (rtEffects&128u);
    const auto previousScale=inputScale.level;
    inputScale.Update(packOnly,timing.reset,dynamicScene.rasterMs,rtTargetFps);
    const UINT activeWidth=inputScale.Size(live.width),activeHeight=inputScale.Size(live.height);
    if (previousScale!=inputScale.level)
        Log("status stage=fsr-active input=%ux%u allocation=%ux%u raster_ms=%.3f",
            activeWidth,activeHeight,live.width,live.height,dynamicScene.rasterMs);
    const bool reset = timing.reset;
    const fsr_live::Matrix reproject = reset ? fsr_live::Matrix{} :
        fsr_live::Multiply(live.previousCamera.viewProjection, fsr_live::Inverse(camera.viewProjection));
    IDirect3DTexture9* objectMotion = motion.written && motion.texture && motion.width == live.width && motion.height == live.height
        ? motion.texture : nullptr;

    const bool haveGBuffer = gbufferTargets.device == device && gbufferTargets.written &&
        gbufferTargets.width == live.width && gbufferTargets.height == live.height;
    auto* albedo = haveGBuffer ? gbufferTargets.textures[1] : nullptr;
    auto* spec = rtEnhancedInputs && haveGBuffer && gbufferTargets.specularWritten
        ? gbufferTargets.textures[2] : nullptr;
    if (!fearInputPass.Decode(device, source, SceneDepth(), objectMotion, albedo, spec,
            gbufferTargets.specularSrgb, reproject,
            static_cast<float>(camera.zFromW), static_cast<float>(camera.zIntercept), static_cast<float>(clipScale),
            !reset, live.width, live.height, outputWidth, outputHeight, activeWidth, activeHeight))
        return;

    IDirect3DTexture9* rtNormTex = nullptr;
    IDirect3DTexture9* rtSpecTex = nullptr;
    IDirect3DTexture9* rtDiffTex = nullptr;
    IDirect3DTexture9* rtReflOut = nullptr;
    if (live.bridge->HasUniversalRt() && haveGBuffer && gbufferTargets.textures[0]) {
        if (fearInputPass.PackRtGbuffer(device, gbufferTargets.textures[0], gbufferTargets.srgb,
                gbufferTargets.specularWritten ? gbufferTargets.textures[2] : nullptr,
                gbufferTargets.specularSrgb, albedo, static_cast<float>(camera.zFromW),
                static_cast<float>(camera.zIntercept), live.width, live.height)) {
            rtNormTex = fearInputPass.rtNormalBGRA;
            rtSpecTex = fearInputPass.rtSpecularBGRA;
            if (live.bridge->HasUniversalRtDiffuse()) rtDiffTex = albedo;
            if (rtReflections && live.bridge->HasUniversalRtReflection())
                rtReflOut = RtReflectionTargetForFrame(device, true, live.width, live.height);
            RtWriteUniversalPacket(camera, reset, rtDiffTex != nullptr, rtReflOut != nullptr, sinceLast);
        }
    }

    live.bridge->Flush();
    const std::uint64_t value = live.value + 1;
    if (!live.bridge->SubmitUniversalFrame(fearInputPass.colorF16, fearInputPass.depthR32, fearInputPass.motionRG16,
            fearInputPass.outputF16, value, rtNormTex, rtSpecTex, rtDiffTex, rtReflOut)) {
        LiveFail("universal-submit", live.bridge->failure, live.bridge->result);
        return;
    }
    live.value = value;

    auto& shared = *live.universalHelper.shared;
    live.lastEvaluate = start;
    shared.WaitValue = value;
    shared.SignalValue = value;
    shared.RenderWidth = activeWidth;
    shared.RenderHeight = activeHeight;
    shared.JitterX = live.jitterPixels[0] * float(activeWidth)/float(live.width);
    shared.JitterY = live.jitterPixels[1] * float(activeHeight)/float(live.height);
    shared.MotionScaleX = float(activeWidth);
    shared.MotionScaleY = float(activeHeight);
    shared.CameraNear = static_cast<float>(camera.nearPlane * 0.01);
    shared.CameraFar = static_cast<float>((camera.farPlane > 0 ? camera.farPlane : 10000.0) * 0.01);
    shared.CameraFovY = static_cast<float>(camera.verticalFov);
    shared.FrameTimeMs = timing.milliseconds;
    shared.Sharpness = live.sharpness;
    shared.Reset = reset ? 1u : 0u;
    shared.GenerateReset = shared.Reset;
    shared.FrameId = ++live.frameId;
    shared.HasReactive = 0;
    shared.HasRtMaterial = 0;
    shared.HudLess = (live.fgEnabled && live.bridge->HasUniversalFg()) ? 1u : 0u;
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
    RtCopied(rtReflOut != nullptr, false);
    IDirect3DSurface9* target = source;
    if (scaled && (FAILED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &target)) || !target)) return;
    if (!fearInputPass.Encode(device,target,outputWidth,outputHeight,rtView==5 ? rtReflOut : nullptr)) {
        if (scaled) IDirect3DSurface9_Release(target);
        RtCopied(false,false);
        return;
    }
    liveHudLessSaved = false;
    if (live.fgEnabled && live.bridge->HasUniversalFg() && fearInputPass.EnsureFgSurfaces(device, outputWidth, outputHeight)) {
        liveHudLessSaved = SUCCEEDED(original.StretchRect(device, target, nullptr, fearInputPass.fgHudLessSurface, nullptr, D3DTEXF_NONE));
    }
    if (scaled) IDirect3DSurface9_Release(target);
    // Count frames that would have discarded history under the old 1% FOV rule.
    if (live.hasPreviousCamera && std::abs(camera.verticalFov - live.previousCamera.verticalFov) >
        0.01 * std::max(camera.verticalFov, live.previousCamera.verticalFov)) {
        ++live.zoomFrames;
        if (reset) ++live.zoomResets;
    }
    live.previousCamera = camera;
    live.hasPreviousCamera = true;
    live.reset = false;
    live.wroteOutput = true;
    ++live.evaluatedFrames;

    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    const double ms = live.frequency.QuadPart ? double(end.QuadPart - start.QuadPart) * 1000.0 / double(live.frequency.QuadPart) : 0.0;
    live.cpuMs += ms;
    live.cpuMaxMs = std::max(live.cpuMaxMs, ms);
}

// Optional FSR Frame Generation at Present: generate the intermediate frame and present it before the real frame.
void LiveGenerateFrame(IDirect3DDevice9* device, const RECT* source, const RECT* destination,
    HWND window, const RGNDATA* dirtyRegion)
{
    if (!live.wroteOutput || !live.fgEnabled || !live.bridge || !live.bridge->HasUniversalFg() || !live.helperStarted) return;
    const UINT ow = live.bridge->OutputWidth();
    const UINT oh = live.bridge->OutputHeight();
    if (!fearInputPass.EnsureFgSurfaces(device, ow, oh)) return;
    IDirect3DSurface9* back = nullptr;
    if (FAILED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) || !back) return;
    live.bridge->Flush();
    const std::uint64_t value = live.value + 1;
    if (live.bridge->SubmitUniversalGenerate(back, liveHudLessSaved ? fearInputPass.fgHudLessSurface : nullptr,
            fearInputPass.fgGeneratedSurface, value)) {
        live.value = value;
        auto& shared = *live.universalHelper.shared;
        shared.WaitValue = value;
        shared.SignalValue = value;
        shared.FrameId = live.frameId;
        // Preserve the reset acknowledged by Evaluate, including a helper
        // timeout or camera cut. live.reset now belongs to the next frame.
        shared.GenerateReset = (shared.GenerateReset || shared.Reset || live.reset) ? 1u : 0u;
        shared.MaxLuminance = 1000.0f;
        if (live.universalHelper.Call(UpscalerProtocol::Command::Generate, 5000)) {
            if (!live.bridge->WaitOnCpu() || live.bridge->FinishOutput()) {
                if (SUCCEEDED(original.StretchRect(device, back, nullptr, fearInputPass.fgSavedSurface, nullptr, D3DTEXF_NONE)) &&
                    SUCCEEDED(original.StretchRect(device, fearInputPass.fgGeneratedSurface, nullptr, back, nullptr, D3DTEXF_NONE))) {
                    if (SUCCEEDED(original.Present(device, source, destination, window, dirtyRegion))) {
                        IDirect3DSurface9_Release(back);
                        back = nullptr;
                        original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back);
                    }
                    if (back) original.StretchRect(device, fearInputPass.fgSavedSurface, nullptr, back, nullptr, D3DTEXF_NONE);
                }
            }
        }
    }
    if (back) IDirect3DSurface9_Release(back);
    liveHudLessSaved = false;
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
                "object_motion_draws=%u object_motion_matched=%u object_motion_skipped=%u zoom_frames=%u zoom_resets=%u",
                live.frames, live.evaluatedFrames, live.noCopy, live.noDepth, live.noCamera,
                live.evaluatedFrames ? live.cpuMs / live.evaluatedFrames : 0.0, live.cpuMaxMs, live.jitteredDraws, live.unjitteredDraws,
                live.afterCopyDraws, motion.draws, motion.matched, motion.skipped, live.zoomFrames, live.zoomResets);
            live.zoomFrames = live.zoomResets = 0;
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
    rtFlashCandidates.clear();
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
