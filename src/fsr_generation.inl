    // Called after Finish, before the game composites its separate HUD on both frames.
    bool Generate(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* color,
        ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* output, const Frame& frame,
        const fsr_live::Camera& camera, std::uint64_t id)
    {
        if (generationFailed) return false;
        if (!generation) {
            ffxCreateBackendDX12Desc backend{};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device = device;
            ffxCreateContextDescFrameGenerationVersion version{};
            version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
            version.header.pNext = &backend.header;
            version.version = FFX_FRAMEGENERATION_VERSION;
            ffxCreateContextDescFrameGeneration create{};
            create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
            create.header.pNext = &version.header;
            create.flags = frame.cameraFar == 0 ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE : 0;
            create.displaySize = {frame.outputWidth, frame.outputHeight};
            create.maxRenderSize = {maxWidth, maxHeight};
            create.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
            if (api.CreateContext(&generation, &create.header, nullptr) != FFX_API_RETURN_OK) {
                generationFailed = true;
                generation = nullptr;
                return false;
            }
        }
        ffxConfigureDescFrameGeneration config{};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.frameGenerationEnabled = true;
        config.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
        config.generationRect = {0, 0, int(frame.outputWidth), int(frame.outputHeight)};
        config.frameID = id;
        if (api.Configure(&generation, &config.header) != FFX_API_RETURN_OK) return false;

        ffxDispatchDescFrameGenerationPrepareV2 prepare{};
        prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        prepare.frameID = id;
        prepare.flags = config.flags;
        prepare.commandList = list;
        prepare.renderSize = {frame.width, frame.height};
        prepare.jitterOffset = {frame.jitterX, frame.jitterY};
        prepare.motionVectorScale = {1.f, 1.f};
        prepare.frameTimeDelta = frame.frameTime;
        prepare.reset = frame.reset || !lastGenerated || lastGenerated + 1 != id;
        prepare.cameraNear = frame.cameraNear;
        prepare.cameraFar = frame.cameraFar ? frame.cameraFar : 1e8f;
        prepare.cameraFovAngleVertical = frame.verticalFov;
        prepare.viewSpaceToMetersFactor = 0.01f;
        prepare.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        prepare.motionVectors = ffxApiGetResourceDX12(motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        const auto inverse = fsr_live::Inverse(camera.viewProjection);
        for (int i = 0; i < 3; ++i) prepare.cameraPosition[i] = float(inverse[i][2] / inverse[3][2]);
        const auto axis = [&](int row, float* out) {
            const auto& v = camera.viewProjection[row];
            const double n = std::sqrt(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
            for (int i = 0; i < 3; ++i) out[i] = float(v[i] / n);
        };
        axis(0, prepare.cameraRight);
        axis(1, prepare.cameraUp);
        axis(3, prepare.cameraForward);
        if (api.Dispatch(&generation, &prepare.header) != FFX_API_RETURN_OK) return false;

        ffxDispatchDescFrameGeneration dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        dispatch.commandList = list;
        dispatch.presentColor = ffxApiGetResourceDX12(color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.outputs[0] = ffxApiGetResourceDX12(output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatch.numGeneratedFrames = 1;
        dispatch.reset = prepare.reset;
        dispatch.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        dispatch.minMaxLuminance[1] = 100.f;
        dispatch.generationRect = config.generationRect;
        dispatch.frameID = id;
        if (api.Dispatch(&generation, &dispatch.header) != FFX_API_RETURN_OK) return false;
        lastGenerated = id;
        return !prepare.reset && dispatch.numGeneratedFrames == 1;
    }
