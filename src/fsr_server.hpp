// FEAR.FsrReplay.exe --serve: FSR for every frame of the running game, see fsr_link.hpp. Included by fsr_replay.cpp
// inside its anonymous namespace, after Upscaler.

// Needs <dxgi1_4.h> and fsr_link.hpp, included at the top of fsr_replay.cpp
#include "fsr_prepare.h"
#include "rt_server.hpp"

class Server {
public:
    Server(HANDLE mapping, HANDLE request, HANDLE response, HANDLE game, HANDLE scene)
        : mapping_(mapping), request_(request), response_(response), game_(game), sceneMapping_(scene) {}

    ~Server()
    {
        if (queue_ && localFence_) WaitIdle();
        upscaler_.Destroy();
        if (shared_) UnmapViewOfFile(shared_);
        if (sceneView_) UnmapViewOfFile(sceneView_);
        if (sceneMapping_) CloseHandle(sceneMapping_);
        for (auto handle : {mapping_, request_, response_, game_}) {
            if (handle) CloseHandle(handle);
        }
        if (fenceEvent_) CloseHandle(fenceEvent_);
    }

    int Run()
    {
        shared_ = static_cast<fsr_link::Shared*>(MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(fsr_link::Shared)));
        if (!shared_ || shared_->magic != fsr_link::Magic || shared_->version != fsr_link::Version) {
            Log("The game's request block is missing or from another version");
            return 3;
        }
        Log("Started for process %u", shared_->gameProcessId);
        // The game's GPU work waits for what this submits: the helper must get the CPU soon after a request
        const bool raised = SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS) &&
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        Log("Priority %s", raised ? "raised" : "unchanged");

        std::uint32_t serial = shared_->requestSerial;
        try {
            CreateDevice();
            upscaler_.Load();
            CreatePipelines();
            StartScene();
            Respond(serial, true, "%s", adapterName_);
            LogMemory();
        } catch (const std::exception& error) {
            Log("Start failed: %s", error.what());
            Respond(serial, false, "%s", error.what());
            return 2;
        }

        const HANDLE handles[] = {request_, game_};
        for (;;) {
            const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (wait != WAIT_OBJECT_0) {
                Log(wait == WAIT_OBJECT_0 + 1 ? "The game exited" : "Waiting for requests failed");
                break;
            }
            MemoryBarrier();
            serial = shared_->requestSerial;
            MemoryBarrier();
            const auto command = shared_->command;
            if (command == fsr_link::Command::Shutdown) {
                Respond(serial, true, "stopping");
                break;
            }
            try {
                if (command == fsr_link::Command::Configure) {
                    Configure();
                    Respond(serial, true, "configured %ux%u to %ux%u", width_, height_, outputWidth_, outputHeight_);
                } else if (command == fsr_link::Command::Evaluate || command == fsr_link::Command::TraceDiffuse) {
                    // A removed device takes every list without an error and runs none: the output would stay the
                    // last frame before it for good. Fail instead, so the game turns FSR off and shows its own frame
                    if (device_ && device_->GetDeviceRemovedReason() != S_OK) throw std::runtime_error("the D3D12 device was removed");
                    Evaluate(command == fsr_link::Command::TraceDiffuse);
                    Respond(serial, true, "");
                } else {
                    Respond(serial, true, "");
                }
            } catch (const std::exception& error) {
                Log("Request %u failed: %s", unsigned(command), error.what());
                LogDeviceRemoved();
                // The game's copy of the output waits for this frame's fence value: let it go
                if (command == fsr_link::Command::Evaluate || command == fsr_link::Command::TraceDiffuse) LetGo(shared_->fenceValue);
                Respond(serial, false, "%s", error.what());
            }
            LogMemory();
        }
        Log("Stopped after %llu frames", static_cast<unsigned long long>(frames_));
        return 0;
    }

private:
    static constexpr unsigned Slots = 3;
    static constexpr unsigned StatsFrames = 600;

    struct PrepareConstants {
        float reproject[4][4];
        float zFromW;
        float zIntercept;
        float clipScale;
        float hasPrevious;
        std::uint32_t width;
        std::uint32_t height;
        std::uint32_t objectMotion;
        float reactive;
        std::uint32_t specularSrgb;
        std::uint32_t fog, inputWidth, inputHeight;
    };
    static_assert(sizeof(PrepareConstants) == 28 * 4);

    // Four consecutive SRVs and UAVs per table. Fog SRVs follow the command allocator ring.
    enum Descriptor : unsigned {
        SharedColorRead, SharedDepthRead, SharedMotionRead, SharedSpecularRead, ColorWrite, DepthWrite, MotionWrite,
        ReactiveWrite, UpscaledRead, NullRead, NullRead2, NullRead3, SharedOutputWrite, NullWrite1, NullWrite2, NullWrite3,
        FogTable, DescriptorCount = FogTable + 4 * Slots
    };

    HANDLE mapping_, request_, response_, game_;
    fsr_link::Shared* shared_ = nullptr;

    // The ray-traced scene, with [RayTracing] on in the game (rt_link.hpp)
    HANDLE sceneMapping_ = nullptr;
    std::uint8_t* sceneView_ = nullptr;
    rt_server::Scene scene_;

    void StartScene()
    {
        if (!sceneMapping_) return;
        sceneView_ = static_cast<std::uint8_t*>(MapViewOfFile(sceneMapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, rt_link::Size));
        if (!sceneView_) {
            Log("Ray tracing: the scene mapping could not be mapped (%lu)", GetLastError());
            return;
        }
        auto& header = *reinterpret_cast<rt_link::Header*>(sceneView_);
        if (header.magic != rt_link::Magic || header.version != rt_link::Version) {
            Log("Ray tracing off: incompatible scene mapping");
            UnmapViewOfFile(sceneView_);
            sceneView_ = nullptr;
            return;
        }
        char why[sizeof(header.message)]{};
        bool ready = false;
        try {
            ready = scene_.Init(device_.Get(), queue_.Get(), &Server::Log, why, sizeof(why));
        } catch (const std::exception& error) {
            std::snprintf(why, sizeof(why), "%s", error.what());
        }
        if (!ready) Log("Ray tracing off: %s", why);
        std::memcpy(header.message, why, sizeof(header.message));
        MemoryBarrier();
        header.state = ready ? rt_link::State::Ready : rt_link::State::Unsupported;
    }

    // The scene's payload, read while the game waits for this Evaluate's answer; a failure turns ray tracing off only
    void UpdateScene()
    {
        if (!sceneView_ || !scene_.Ready()) return;
        auto& header = *reinterpret_cast<rt_link::Header*>(sceneView_);
        if (header.state != rt_link::State::Ready) return;
        try {
            scene_.Update(header, sceneView_);
        } catch (const std::exception& error) {
            Log("Ray tracing failed: %s", error.what());
            LogDeviceRemoved();
            std::snprintf(header.message, sizeof(header.message), "%s", error.what());
            header.state = rt_link::State::Failed;
        }
    }

    ComPtr<ID3D12Device> device_;
    ComPtr<IDXGIAdapter3> memoryAdapter_;
    ULONGLONG lastMemoryLog_ = 0;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> allocators_[Slots];
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> localFence_;
    HANDLE fenceEvent_ = nullptr;
    std::uint64_t localValue_ = 0;
    std::uint64_t slotValues_[Slots]{};
    bool slotTimed_[Slots]{}, slotDiffuse_[Slots]{};
    double pendingDiffuseGpuMs_ = 0, pendingDiffuseCpuMs_ = 0;
    unsigned slot_ = 0;
    char adapterName_[128]{};

    ComPtr<ID3D12RootSignature> rootSignature_;
    ComPtr<ID3D12PipelineState> prepare_;
    ComPtr<ID3D12PipelineState> finish_;
    ComPtr<ID3D12PipelineState> stretch_;
    ComPtr<ID3D12DescriptorHeap> heap_;
    UINT descriptorSize_ = 0;
    ComPtr<ID3D12QueryHeap> timestamps_;
    ComPtr<ID3D12Resource> timestampReadback_;
    std::uint64_t timestampFrequency_ = 0;

    ComPtr<ID3D12Fence> inputFence_;
    ComPtr<ID3D12Fence> outputFence_;
    ComPtr<ID3D12Resource> sharedTextures_[fsr_link::TextureCount];
    ComPtr<ID3D12Resource> uavTextures_[fsr_link::TextureCount]; // Wine: private UAV targets copied to sharedTextures_
    bool wine_ = false;
    bool cpuSync_ = false;
    ComPtr<ID3D12Resource> color_, depth_, motion_, upscaled_;
    ComPtr<ID3D12Resource> reactive_; // FSR's reactive mask, kept in the unordered-access state
    std::uint32_t width_ = 0, height_ = 0, outputWidth_ = 0, outputHeight_ = 0;

    Upscaler upscaler_;
    bool contextReady_ = false;
    bool contextInfinite_ = false;
    fsr_live::Camera previous_{};
    bool hasPrevious_ = false;
    float previousJitter_[2]{};

    std::uint64_t frames_ = 0;
    unsigned statsFrames_ = 0, statsGpuFrames_ = 0, statsPassthrough_ = 0;
    double statsCpu_ = 0, statsCpuMax_ = 0, statsGpu_ = 0, statsGpuMax_ = 0;

    // Once, when the device is gone: the reason, the command lists that did not finish and where in them, and the
    // page fault's address with the allocations there
    void LogDeviceRemoved()
    {
        static bool logged = false;
        if (logged || !device_) return;
        const HRESULT reason = device_->GetDeviceRemovedReason();
        if (reason == S_OK) return;
        logged = true;
        Log("Device removed: reason %08lX", static_cast<unsigned long>(reason));
        ComPtr<ID3D12DeviceRemovedExtendedData> dred;
        if (FAILED(device_.As(&dred))) {
            Log("Device removed: no DRED on this system");
            return;
        }
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&crumbs))) {
            unsigned lists = 0;
            for (auto* node = crumbs.pHeadAutoBreadcrumbNode; node && lists < 16; node = node->pNext) {
                const UINT done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
                if (done >= node->BreadcrumbCount) continue;
                ++lists;
                Log("Device removed: list %s on queue %s stopped at %u of %u, next operation %d",
                    node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "?",
                    node->pCommandQueueDebugNameA ? node->pCommandQueueDebugNameA : "?", done, node->BreadcrumbCount,
                    node->pCommandHistory && done < node->BreadcrumbCount ? int(node->pCommandHistory[done]) : -1);
                for (UINT i = done >= 3 ? done - 3 : 0; i < std::min(node->BreadcrumbCount, done + 3); ++i)
                    Log("Device removed:   operation %u: %d%s", i, int(node->pCommandHistory[i]), i == done ? " <- next" : "");
            }
        }
        D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault))) {
            Log("Device removed: page fault at 0x%llX", static_cast<unsigned long long>(fault.PageFaultVA));
            unsigned count = 0;
            for (auto* node = fault.pHeadExistingAllocationNode; node && count < 8; node = node->pNext, ++count)
                Log("Device removed:   allocation there: %s type %d", node->ObjectNameA ? node->ObjectNameA : "?", int(node->AllocationType));
            count = 0;
            for (auto* node = fault.pHeadRecentFreedAllocationNode; node && count < 8; node = node->pNext, ++count)
                Log("Device removed:   recently freed there: %s type %d", node->ObjectNameA ? node->ObjectNameA : "?", int(node->AllocationType));
        }
    }

    static void Log(const char* format, ...)
    {
        SYSTEMTIME time;
        GetLocalTime(&time);
        std::printf("[%02u:%02u:%02u.%03u] [Helper] ", unsigned(time.wHour), unsigned(time.wMinute),
            unsigned(time.wSecond), unsigned(time.wMilliseconds));
        va_list args;
        va_start(args, format);
        std::vprintf(format, args);
        va_end(args);
        std::printf("\r\n");
        std::fflush(stdout);
    }

    void LogMemory()
    {
        const auto now = GetTickCount64();
        if (lastMemoryLog_ && now - lastMemoryLog_ < 10000) return;
        lastMemoryLog_ = now;
        const auto memory = process_memory::Read();
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
        const bool haveLocal = memoryAdapter_ &&
            SUCCEEDED(memoryAdapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local));
        const bool haveNonLocal = memoryAdapter_ &&
            SUCCEEDED(memoryAdapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal));
        constexpr double mib = process_memory::BytesPerMiB;
        Log("status stage=memory process=helper pid=%lu private_mib=%.1f working_set_mib=%.1f handles=%lu "
            "gpu_local_mib=%.1f gpu_local_budget_mib=%.1f gpu_non_local_mib=%.1f gpu_non_local_budget_mib=%.1f",
            GetCurrentProcessId(), memory.privateMiB, memory.workingSetMiB, memory.handles,
            haveLocal ? double(local.CurrentUsage) / mib : -1.0, haveLocal ? double(local.Budget) / mib : -1.0,
            haveNonLocal ? double(nonLocal.CurrentUsage) / mib : -1.0, haveNonLocal ? double(nonLocal.Budget) / mib : -1.0);
    }

    void Respond(std::uint32_t serial, bool ok, const char* format, ...)
    {
        va_list args;
        va_start(args, format);
        std::vsnprintf(shared_->message, sizeof(shared_->message), format, args);
        va_end(args);
        shared_->status = ok ? fsr_link::Status::Ok : fsr_link::Status::Failed;
        MemoryBarrier();
        shared_->responseSerial = serial;
        SetEvent(response_);
    }

    void CreateDevice()
    {
        ComPtr<IDXGIFactory4> factory;
        Check(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())), "CreateDXGIFactory1");
        const LUID luid{shared_->adapterLuidLow, shared_->adapterLuidHigh};
        ComPtr<IDXGIAdapter1> adapter;
        Check(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.GetAddressOf())), "Find the game's adapter");
        adapter.As(&memoryAdapter_);
        DXGI_ADAPTER_DESC1 description{};
        adapter->GetDesc1(&description);
        std::snprintf(adapterName_, sizeof(adapterName_), "%ls", description.Description);
        Log("Adapter: %s", adapterName_);
        // Device Removed Extended Data: if the GPU drops the device, the log can say which command and which memory
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(dred.GetAddressOf())))) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
        Check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device_.GetAddressOf())), "D3D12CreateDevice");

        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        if (FAILED(device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue_.GetAddressOf())))) {
            queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            Check(device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue_.GetAddressOf())), "CreateCommandQueue");
        }
        for (auto& allocator : allocators_) {
            Check(device_->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(allocator.GetAddressOf())), "CreateCommandAllocator");
        }
        Check(device_->CreateCommandList(0, queueDesc.Type, allocators_[0].Get(), nullptr, IID_PPV_ARGS(list_.GetAddressOf())),
            "CreateCommandList");
        Check(list_->Close(), "Close command list");
        Check(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(localFence_.GetAddressOf())), "CreateFence");
        fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent_) throw std::runtime_error("CreateEvent failed");
        Check(device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(inputFence_.GetAddressOf())), "Create input fence");
        Check(device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(outputFence_.GetAddressOf())), "Create output fence");

        D3D12_QUERY_HEAP_DESC queries{};
        queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        queries.Count = Slots * 2;
        if (SUCCEEDED(queue_->GetTimestampFrequency(&timestampFrequency_)) && timestampFrequency_ &&
            SUCCEEDED(device_->CreateQueryHeap(&queries, IID_PPV_ARGS(timestamps_.GetAddressOf())))) {
            timestampReadback_ = Buffer(D3D12_HEAP_TYPE_READBACK, Slots * 2 * sizeof(std::uint64_t), D3D12_RESOURCE_STATE_COPY_DEST);
        }
    }

    ComPtr<ID3D12Resource> Buffer(D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_STATES state)
    {
        const D3D12_HEAP_PROPERTIES properties{heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> resource;
        Check(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
            IID_PPV_ARGS(resource.GetAddressOf())), "Create buffer");
        return resource;
    }

    ComPtr<ID3D12Resource> Texture2D(std::uint32_t width, std::uint32_t height, DXGI_FORMAT format, bool unorderedAccess,
        bool shared, D3D12_RESOURCE_STATES state)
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
        desc.Flags = unorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> resource;
        Check(device_->CreateCommittedResource(&properties, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, &desc,
            state, nullptr, IID_PPV_ARGS(resource.GetAddressOf())), "Create texture");
        return resource;
    }

    void CreatePipelines()
    {
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
        ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 0};
        D3D12_ROOT_PARAMETER parameters[3]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[0].Constants = {0, 0, sizeof(PrepareConstants) / 4};
        for (unsigned i = 0; i < 2; ++i) {
            parameters[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameters[1 + i].DescriptorTable = {1, &ranges[i]};
        }
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        const D3D12_ROOT_SIGNATURE_DESC desc{3, parameters, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, error;
        Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.GetAddressOf(), error.GetAddressOf()),
            "Serialize root signature");
        Check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
            IID_PPV_ARGS(rootSignature_.GetAddressOf())), "CreateRootSignature");

        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
        pipeline.pRootSignature = rootSignature_.Get();
        pipeline.CS = {PrepareShader, sizeof(PrepareShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(prepare_.GetAddressOf())), "Create prepare pipeline");
        pipeline.CS = {FinishShader, sizeof(FinishShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(finish_.GetAddressOf())), "Create finish pipeline");
        pipeline.CS = {StretchShader, sizeof(StretchShader)};
        Check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(stretch_.GetAddressOf())), "Create stretch pipeline");

        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.NumDescriptors = DescriptorCount;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(heap_.GetAddressOf())), "CreateDescriptorHeap");
        descriptorSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(Descriptor index) const
    {
        auto handle = heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(index) * descriptorSize_;
        return handle;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE Gpu(Descriptor index) const
    {
        auto handle = heap_->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += UINT64(index) * descriptorSize_;
        return handle;
    }

    void Read(Descriptor index, ID3D12Resource* resource, DXGI_FORMAT format)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(resource, &view, Cpu(index));
    }

    void Write(Descriptor index, ID3D12Resource* resource, DXGI_FORMAT format)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = format;
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(resource, nullptr, &view, Cpu(index));
    }

    void WaitIdle()
    {
        queue_->Signal(localFence_.Get(), ++localValue_);
        WaitLocal(localValue_);
    }

    void WaitLocal(std::uint64_t value)
    {
        if (localFence_->GetCompletedValue() >= value) return;
        Check(localFence_->SetEventOnCompletion(value, fenceEvent_), "SetEventOnCompletion");
        if (WaitForSingleObject(fenceEvent_, 10000) != WAIT_OBJECT_0) throw std::runtime_error("The helper's GPU work timed out");
    }

    HANDLE Share(ID3D12DeviceChild* object)
    {
        HANDLE own = nullptr, theirs = nullptr;
        Check(device_->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &own), "CreateSharedHandle");
        const BOOL duplicated = DuplicateHandle(GetCurrentProcess(), own, game_, &theirs, 0, FALSE,
            DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
        if (!duplicated || !theirs) throw std::runtime_error("Cannot hand a shared resource to the game");
        return theirs;
    }

    ID3D12Resource* WriteTarget(fsr_link::Texture texture) const
    {
        return (wine_ && uavTextures_[texture]) ? uavTextures_[texture].Get() : sharedTextures_[texture].Get();
    }

    void CopyFromUav(ID3D12GraphicsCommandList* list, fsr_link::Texture texture) const
    {
        if (!wine_ || !uavTextures_[texture] || !sharedTextures_[texture]) return;
        D3D12_RESOURCE_BARRIER barriers[2];
        Transition(barriers[0], uavTextures_[texture].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(barriers[1], sharedTextures_[texture].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(2, barriers);
        list->CopyResource(sharedTextures_[texture].Get(), uavTextures_[texture].Get());
        for (auto& barrier : barriers) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(2, barriers);
    }

    void Configure()
    {
        const std::uint32_t width = shared_->width, height = shared_->height;
        const std::uint32_t outputWidth = shared_->outputWidth, outputHeight = shared_->outputHeight;
        if (!fsr_live::ValidSize(width, height) || outputWidth < width || outputHeight < height ||
            outputWidth > fsr_live::MaxOutputExtent || outputHeight > fsr_live::MaxOutputExtent) {
            throw std::runtime_error("Invalid render or output size");
        }
        WaitIdle();
        upscaler_.Destroy();
        contextReady_ = false;
        hasPrevious_ = false;
        for (auto& texture : sharedTextures_) texture.Reset();
        for (auto& texture : uavTextures_) texture.Reset();
        color_.Reset();
        depth_.Reset();
        motion_.Reset();
        upscaled_.Reset();
        width_ = height_ = outputWidth_ = outputHeight_ = 0;
        wine_ = (shared_->configureFlags & fsr_link::ConfigureWine) != 0;
        cpuSync_ = false;
        if (wine_) {
            inputFence_.Reset();
            outputFence_.Reset();
            HANDLE inHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared_->inputFenceHandle));
            HANDLE outHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared_->outputFenceHandle));
            shared_->inputFenceHandle = 0;
            shared_->outputFenceHandle = 0;
            bool opened = false;
            if ((shared_->configureFlags & fsr_link::ConfigureGameFence) && inHandle && outHandle) {
                opened = SUCCEEDED(device_->OpenSharedHandle(inHandle, IID_PPV_ARGS(inputFence_.GetAddressOf()))) &&
                    SUCCEEDED(device_->OpenSharedHandle(outHandle, IID_PPV_ARGS(outputFence_.GetAddressOf())));
            }
            if (inHandle) CloseHandle(inHandle);
            if (outHandle) CloseHandle(outHandle);
            if (!opened) {
                inputFence_.Reset();
                outputFence_.Reset();
                shared_->configureFlags &= ~fsr_link::ConfigureGameFence;
                cpuSync_ = true;
            }
        }

        constexpr auto rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
        sharedTextures_[fsr_link::Color] = Texture2D(width, height, rgba, false, true, D3D12_RESOURCE_STATE_COMMON);
        sharedTextures_[fsr_link::PackedDepth] = Texture2D(width, height, rgba, false, true, D3D12_RESOURCE_STATE_COMMON);
        sharedTextures_[fsr_link::ObjectMotion] = Texture2D(width, height, rgba, false, true, D3D12_RESOURCE_STATE_COMMON);
        sharedTextures_[fsr_link::ReflectionNormals] = Texture2D(width, height, rgba, false, true, D3D12_RESOURCE_STATE_COMMON);
        sharedTextures_[fsr_link::ReflectionSpecular] = Texture2D(width, height, rgba, false, true, D3D12_RESOURCE_STATE_COMMON);
        sharedTextures_[fsr_link::ReflectionSource] = Texture2D(width, height, rgba, false, true, D3D12_RESOURCE_STATE_COMMON);
        sharedTextures_[fsr_link::NativeColor] = Texture2D(width, height, rgba, false, true, D3D12_RESOURCE_STATE_COMMON);
        sharedTextures_[fsr_link::AmbientColor] = Texture2D(width, height, rgba, false, true, D3D12_RESOURCE_STATE_COMMON);
        if (outputWidth > width && outputHeight > height) {
            sharedTextures_[fsr_link::Generated] = Texture2D(outputWidth, outputHeight, rgba, !wine_, true, D3D12_RESOURCE_STATE_COMMON);
            if (wine_) uavTextures_[fsr_link::Generated] = Texture2D(outputWidth, outputHeight, rgba, true, false, D3D12_RESOURCE_STATE_COMMON);
        }
        sharedTextures_[fsr_link::Output] = Texture2D(outputWidth, outputHeight, rgba, !wine_, true, D3D12_RESOURCE_STATE_COMMON);
        if (wine_) uavTextures_[fsr_link::Output] = Texture2D(outputWidth, outputHeight, rgba, true, false, D3D12_RESOURCE_STATE_COMMON);
        // The occlusion and the bounce at half the render size, the reflections at the render size (rt_server.hpp Trace)
        for (auto texture : {fsr_link::Occlusion, fsr_link::Bounce, fsr_link::Reflection, fsr_link::LampShadows}) {
            const bool shadows = texture == fsr_link::LampShadows, full = texture == fsr_link::Reflection;
            const std::uint32_t w = shadows ? rt_link::ShadowWidth : full ? width : (width + 1) / 2;
            const std::uint32_t h = shadows ? rt_link::ShadowHeight : full ? height : (height + 1) / 2;
            sharedTextures_[texture] = Texture2D(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, !wine_, true, D3D12_RESOURCE_STATE_COMMON);
            if (wine_) uavTextures_[texture] = Texture2D(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_COMMON);
        }
        constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        color_ = Texture2D(width, height, rgba, true, false, write);
        reactive_ = Texture2D(width, height, DXGI_FORMAT_R8_UNORM, true, false, write);
        depth_ = Texture2D(width, height, DXGI_FORMAT_R32_FLOAT, true, false, write);
        motion_ = Texture2D(width, height, DXGI_FORMAT_R32G32_FLOAT, true, false, write);
        upscaled_ = Texture2D(outputWidth, outputHeight, rgba, true, false, write);

        Read(SharedColorRead, sharedTextures_[fsr_link::Color].Get(), rgba);
        Read(SharedDepthRead, sharedTextures_[fsr_link::PackedDepth].Get(), rgba);
        Read(SharedMotionRead, sharedTextures_[fsr_link::ObjectMotion].Get(), rgba);
        Write(ColorWrite, color_.Get(), rgba);
        Write(DepthWrite, depth_.Get(), DXGI_FORMAT_R32_FLOAT);
        Write(MotionWrite, motion_.Get(), DXGI_FORMAT_R32G32_FLOAT);
        Read(SharedSpecularRead, sharedTextures_[fsr_link::ReflectionSpecular].Get(), rgba);
        Write(ReactiveWrite, reactive_.Get(), DXGI_FORMAT_R8_UNORM);
        Read(UpscaledRead, upscaled_.Get(), rgba);
        Read(NullRead, nullptr, rgba);
        Read(NullRead2, nullptr, rgba);
        Read(NullRead3, nullptr, rgba);
        for (unsigned i = 0; i < Slots; ++i) {
            Read(Descriptor(FogTable + i * 4), upscaled_.Get(), rgba);
            Read(Descriptor(FogTable + i * 4 + 2), nullptr, rgba);
            Read(Descriptor(FogTable + i * 4 + 3), nullptr, rgba);
        }
        Write(SharedOutputWrite, WriteTarget(fsr_link::Output), rgba);
        Write(NullWrite1, nullptr, DXGI_FORMAT_R32_FLOAT);
        Write(NullWrite2, nullptr, DXGI_FORMAT_R32G32_FLOAT);
        Write(NullWrite3, nullptr, DXGI_FORMAT_R8_UNORM);

        for (unsigned i = 0; i < fsr_link::TextureCount; ++i) {
            shared_->textureHandles[i] = sharedTextures_[i] ? reinterpret_cast<std::uintptr_t>(Share(sharedTextures_[i].Get())) : 0;
        }
        if (!wine_) {
            shared_->inputFenceHandle = reinterpret_cast<std::uintptr_t>(Share(inputFence_.Get()));
            shared_->outputFenceHandle = reinterpret_cast<std::uintptr_t>(Share(outputFence_.Get()));
        }
        width_ = width;
        height_ = height;
        outputWidth_ = outputWidth;
        outputHeight_ = outputHeight;
        Log("Configured: render %ux%u, output %ux%u%s", width, height, outputWidth, outputHeight,
            wine_ ? (cpuSync_ ? " (Wine, CPU sync)" : " (Wine, game fence)") : "");
    }

    static void Transition(D3D12_RESOURCE_BARRIER& barrier, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after)
    {
        barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    }

    // The next command list slot, its last frame's GPU time collected
    ID3D12GraphicsCommandList* BeginList()
    {
        slot_ = (slot_ + 1) % Slots;
        WaitLocal(slotValues_[slot_]);
        if (slotTimed_[slot_]) {
            void* mapped = nullptr;
            const D3D12_RANGE range{slot_ * 16, slot_ * 16 + 16};
            if (SUCCEEDED(timestampReadback_->Map(0, &range, &mapped))) {
                const auto* ticks = reinterpret_cast<const std::uint64_t*>(static_cast<const char*>(mapped) + range.Begin);
                if (ticks[1] > ticks[0]) {
                    const double ms = double(ticks[1] - ticks[0]) * 1000.0 / double(timestampFrequency_);
                    if (slotDiffuse_[slot_]) {
                        pendingDiffuseGpuMs_ = ms;
                    } else {
                        const double frameMs = ms + pendingDiffuseGpuMs_;
                        pendingDiffuseGpuMs_ = 0;
                        statsGpu_ += frameMs;
                        statsGpuMax_ = std::max(statsGpuMax_, frameMs);
                        ++statsGpuFrames_;
                    }
                }
                const D3D12_RANGE none{0, 0};
                timestampReadback_->Unmap(0, &none);
            }
            slotTimed_[slot_] = false;
        }
        Check(allocators_[slot_]->Reset(), "Reset command allocator");
        Check(list_->Reset(allocators_[slot_].Get(), nullptr), "Reset command list");
        return list_.Get();
    }

    // After the game's copies into the shared textures (input fence), before its copy out (output fence)
    void SubmitList(std::uint64_t value)
    {
        Check(list_->Close(), "Close command list");
        if (!cpuSync_) Check(queue_->Wait(inputFence_.Get(), value), "Wait for the game's input");
        ID3D12CommandList* lists[] = {list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        if (!cpuSync_) Check(queue_->Signal(outputFence_.Get(), value), "Signal the output");
        Check(queue_->Signal(localFence_.Get(), ++localValue_), "Signal the helper fence");
        slotValues_[slot_] = localValue_;
        if (cpuSync_) WaitLocal(localValue_);
    }

    void LetGo(std::uint64_t value)
    {
        if (!queue_ || !outputFence_ || !value) return;
        list_->Close(); // fails harmlessly when it was not open
        if (outputFence_->GetCompletedValue() < value) queue_->Signal(outputFence_.Get(), value);
    }

    // The scene itself as the output, when FSR can't run this frame: the frame stays correct, its history is dropped
    void Passthrough(std::uint64_t value, const char* reason)
    {
        static unsigned reported = 0;
        if (reported++ < 5) Log("Passthrough frame: %s", reason);
        hasPrevious_ = false;
        ++statsPassthrough_;
        auto* list = BeginList();
        ID3D12Resource* sharedColor = sharedTextures_[fsr_link::Color].Get();
        ID3D12Resource* sharedOutput = WriteTarget(fsr_link::Output);
        D3D12_RESOURCE_BARRIER barriers[2];
        if (outputWidth_ == width_ && outputHeight_ == height_) {
            Transition(barriers[0], sharedColor, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Transition(barriers[1], sharedOutput, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(2, barriers);
            list->CopyResource(sharedOutput, sharedColor);
        } else {
            Transition(barriers[0], sharedColor, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Transition(barriers[1], sharedOutput, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(2, barriers);
            ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
            list->SetDescriptorHeaps(1, heaps);
            list->SetComputeRootSignature(rootSignature_.Get());
            list->SetComputeRootDescriptorTable(1, Gpu(SharedColorRead));
            list->SetComputeRootDescriptorTable(2, Gpu(SharedOutputWrite));
            list->SetPipelineState(stretch_.Get());
            list->Dispatch((outputWidth_ + 7) / 8, (outputHeight_ + 7) / 8, 1);
        }
        for (auto& barrier : barriers) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(2, barriers);
        CopyFromUav(list, fsr_link::Output);
        SubmitList(value);
    }

    void SkipEvaluation(std::uint64_t value, const char* reason, bool diffuseOnly)
    {
        if (diffuseOnly) {
            // Release the Vulkan copy. The game uses its screen-space passes when diffuseReady is zero.
            BeginList();
            SubmitList(value);
        } else {
            Passthrough(value, reason);
        }
    }

    void Evaluate(bool diffuseOnly)
    {
        shared_->generated = 0;
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t value = shared_->fenceValue;
        const fsr_live::CameraConstants constants = shared_->camera;
        const bool requestedReset = shared_->reset != 0;
        const float frameTime = shared_->frameTimeMs;
        const float sharpness = std::clamp(shared_->sharpness, 0.0f, 1.0f);
        const float jitterX = std::isfinite(shared_->jitterX) ? std::clamp(shared_->jitterX, -1.0f, 1.0f) : 0.0f;
        const float jitterY = std::isfinite(shared_->jitterY) ? std::clamp(shared_->jitterY, -1.0f, 1.0f) : 0.0f;
        if (!width_ || !value) throw std::runtime_error("Evaluate before Configure");
        shared_->diffuseReady = 0;
        UpdateScene();

        fsr_live::Camera camera{};
        try {
            camera = fsr_live::RecoverCamera(constants);
        } catch (const std::exception& error) {
            SkipEvaluation(value, error.what(), diffuseOnly);
            return;
        }
        // Sikkmod encodes through 256-texel lookup maps (the code is about the scaled depth times 2^24) and decodes by
        // 255 * 65536, 0.39 % long, which its own effects never see; the rays need the depth where the scene is
        const double clipScale = double(constants.clipDepthScale) / (256.0 * 65536.0);
        if (!std::isfinite(clipScale) || clipScale <= 0 || camera.verticalFov <= 0 || camera.verticalFov >= 3.14) {
            SkipEvaluation(value, "invalid depth packing or field of view", diffuseOnly);
            return;
        }
        const bool infinite = camera.farPlane == 0;
        if (!contextReady_ || infinite != contextInfinite_) {
            if (contextReady_) WaitIdle();
            upscaler_.Create(device_.Get(), width_, height_, outputWidth_, outputHeight_, infinite);
            contextReady_ = true;
            contextInfinite_ = infinite;
            hasPrevious_ = false;
        }
        const bool reset = requestedReset || !hasPrevious_ || !fsr_live::SameProjection(camera, previous_);

        PrepareConstants prepare{};
        const fsr_live::Matrix reproject = reset ? fsr_live::Matrix{} :
            fsr_live::Multiply(previous_.viewProjection, fsr_live::Inverse(camera.viewProjection));
        for (unsigned row = 0; row < 4; ++row) {
            for (unsigned col = 0; col < 4; ++col) prepare.reproject[row][col] = static_cast<float>(reproject[row][col]);
        }
        prepare.zFromW = static_cast<float>(camera.zFromW);
        prepare.zIntercept = static_cast<float>(camera.zIntercept);
        prepare.clipScale = static_cast<float>(clipScale);
        prepare.hasPrevious = !diffuseOnly && !reset ? 1.0f : 0.0f;
        prepare.inputWidth = width_;
        prepare.inputHeight = height_;
        prepare.width = width_;
        prepare.height = height_;
        prepare.objectMotion = shared_->objectMotion != 0;
        // The G-buffer's specular is in its shared copy only when the game sent it with this frame
        const bool specularSent = !diffuseOnly && (shared_->rtView & fsr_link::RtReflectionNormals) != 0;
        prepare.reactive = specularSent && std::isfinite(shared_->reflectionReactive) ?
            std::clamp(shared_->reflectionReactive, 0.0f, 1.0f) : 0.0f;
        prepare.specularSrgb = (shared_->rtView & fsr_link::RtReflectionNormalsSrgb) != 0;

        auto* list = BeginList();
        const bool timed = timestamps_ && timestampReadback_;
        slotDiffuse_[slot_] = diffuseOnly;
        const auto finishTiming = [&]() {
            if (!timed) return;
            list->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * 2 + 1);
            list->ResolveQueryData(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * 2, 2, timestampReadback_.Get(), slot_ * 16);
            slotTimed_[slot_] = true;
        };
        if (timed) list->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * 2);

        ID3D12Resource* sharedColor = sharedTextures_[fsr_link::Color].Get();
        ID3D12Resource* sharedDepth = sharedTextures_[fsr_link::PackedDepth].Get();
        ID3D12Resource* sharedMotion = sharedTextures_[fsr_link::ObjectMotion].Get();
        ID3D12Resource* sharedOutput = WriteTarget(fsr_link::Output);
        constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_BARRIER barriers[8];
        ID3D12Resource* sharedSpecular = sharedTextures_[fsr_link::ReflectionSpecular].Get();
        Transition(barriers[0], sharedColor, common, read);
        Transition(barriers[1], sharedDepth, common, read);
        Transition(barriers[2], sharedMotion, common, read);
        Transition(barriers[3], sharedSpecular, common, read);
        list->ResourceBarrier(4, barriers);

        ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(rootSignature_.Get());
        list->SetComputeRoot32BitConstants(0, sizeof(prepare) / 4, &prepare, 0);
        list->SetComputeRootDescriptorTable(1, Gpu(SharedColorRead));
        list->SetComputeRootDescriptorTable(2, Gpu(ColorWrite));
        list->SetPipelineState(prepare_.Get());
        list->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);

        Transition(barriers[0], color_.Get(), write, read);
        Transition(barriers[1], depth_.Get(), write, read);
        Transition(barriers[2], motion_.Get(), write, read);
        Transition(barriers[3], sharedColor, read, common);
        Transition(barriers[4], sharedDepth, read, common);
        Transition(barriers[5], sharedMotion, read, common);
        Transition(barriers[6], sharedSpecular, read, common);
        barriers[7] = {};
        barriers[7].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[7].UAV.pResource = reactive_.Get();
        list->ResourceBarrier(8, barriers);

        // Ray-traced occlusion and bounce from the decoded depth and the scene, while the game wants them or a view of them
        const std::uint32_t rtView = std::min<std::uint32_t>(shared_->rtView & fsr_link::RtViewMask, 5);
        const bool reuseDiffuseView = (shared_->rtView & fsr_link::RtDiffuseViewReady) != 0;
        const auto traceView = reuseDiffuseView ? 0u : rtView;
        const bool rtForGame = (shared_->rtView & fsr_link::RtOcclusionForGame) != 0;
        const bool bounceForGame = (shared_->rtView & fsr_link::RtBounceForGame) != 0;
        const bool reflectionForGame = (shared_->rtView & fsr_link::RtReflectionForGame) != 0;
        const bool lampShadows = (shared_->rtView & fsr_link::RtLampShadowsForGame) != 0;
        const bool fog = !diffuseOnly && !rtView && (shared_->effects & 16) && (reflectionForGame || lampShadows);
        bool traced = false;
        if ((traceView || rtForGame || bounceForGame || reflectionForGame || lampShadows) && sceneView_ && scene_.Ready() &&
            reinterpret_cast<const rt_link::Header*>(sceneView_)->state == rt_link::State::Ready) {
            D3D12_RESOURCE_BARRIER handOver[fsr_link::LightingTextures + 5];
            unsigned handed = 0;
            try {
                const fsr_live::Matrix clipToWorld = fsr_live::Inverse(camera.viewProjection);
                float matrix[4][4];
                for (unsigned row = 0; row < 4; ++row)
                    for (unsigned col = 0; col < 4; ++col) matrix[row][col] = static_cast<float>(clipToWorld[row][col]);
                rt_server::Scene::TraceSettings settings;
                settings.frame = frames_ + 1;
                settings.view = traceView;
                settings.bounce = bounceForGame || traceView == 4;
                settings.occlusion = rtForGame || traceView == 1 || traceView == 2;
                settings.reflection = reflectionForGame || rtView == 5;
                settings.reflectionNormalsSrgb = (shared_->rtView & fsr_link::RtReflectionNormalsSrgb) != 0;
                settings.reflectionFullRoughness = shared_->reflectionFullRoughness;
                settings.quality = shared_->quality;
                settings.effects = shared_->effects & (fog ? ~0u : ~16u);
                settings.budgetMs = shared_->budgetMs;
                std::copy_n(shared_->sky, 4, settings.sky);
                settings.fastReflections = (shared_->rtView & fsr_link::RtFastReflections) != 0;
                settings.skip = (shared_->rtView >> fsr_link::RtSkipShift) & fsr_link::RtSkipMask;
                settings.emissiveBoost = std::isfinite(shared_->bounceEmissive) ? std::clamp(shared_->bounceEmissive, 0.0f, 64.0f) : 4.0f;
                settings.ambientScale = std::isfinite(shared_->ambientScale) ? std::clamp(shared_->ambientScale, 0.0f, 64.0f) : 3.14159265f;
                settings.lampLight = (shared_->rtView & fsr_link::RtLampLight) != 0;
                if (fog || lampShadows || settings.lampLight || settings.bounce || (settings.effects & 32)) {
                    const auto& header = *reinterpret_cast<const rt_link::Header*>(sceneView_);
                    settings.lightCount = std::min(header.lightCount, rt_link::MaxLights);
                    settings.shadowLightCount = std::min({header.shadowLightCount, settings.lightCount, rt_link::ShadowLights});
                    std::copy_n(header.lights, settings.lightCount, settings.lights);
                }
                settings.jitterX = jitterX;
                settings.jitterY = jitterY;
                std::copy_n(previousJitter_, 2, settings.previousJitter);
                // The last frame's camera, for the occlusion's history
                settings.historyValid = !reset && hasPrevious_;
                if (settings.historyValid) {
                    const fsr_live::Matrix previousClipToWorld = fsr_live::Inverse(previous_.viewProjection);
                    double eye[4]{};
                    for (unsigned row = 0; row < 4; ++row) {
                        eye[row] = previousClipToWorld[row][2];
                        for (unsigned col = 0; col < 4; ++col)
                            settings.previousWorldToClip[row][col] = static_cast<float>(previous_.viewProjection[row][col]);
                    }
                    for (unsigned i = 0; i < 3; ++i) settings.previousEye[i] = static_cast<float>(eye[i] / eye[3]);
                }
                // The game's copies, in the common state between frames like the other shared textures
                ID3D12Resource* gameOcclusion = rtForGame && rtView != 3 ? WriteTarget(fsr_link::Occlusion) : nullptr;
                ID3D12Resource* gameBounce = bounceForGame && rtView != 3 ? WriteTarget(fsr_link::Bounce) : nullptr;
                ID3D12Resource* gameReflection = reflectionForGame && rtView != 3 ? WriteTarget(fsr_link::Reflection) : nullptr;
                ID3D12Resource* gameShadows = lampShadows ? WriteTarget(fsr_link::LampShadows) : nullptr;
                ID3D12Resource* reflectionNormals = settings.reflection && (shared_->rtView & fsr_link::RtReflectionNormals)
                    ? sharedTextures_[fsr_link::ReflectionNormals].Get() : nullptr;
                ID3D12Resource* reflectionSpecular = reflectionNormals ? sharedTextures_[fsr_link::ReflectionSpecular].Get() : nullptr;
                ID3D12Resource* nativeColor = sharedTextures_[fsr_link::NativeColor].Get();
                const bool hasReflectionSource = (shared_->rtView & fsr_link::RtReflectionSource) != 0;
                auto* reflectionSource = hasReflectionSource ? sharedTextures_[fsr_link::ReflectionSource].Get() : nullptr;
                auto* ambientColor = settings.bounce && (shared_->rtView & fsr_link::RtAmbientColor)
                    ? sharedTextures_[fsr_link::AmbientColor].Get() : nullptr;
                settings.nativeColor = (shared_->rtView & fsr_link::RtNativeColor) != 0;
                for (unsigned row = 0; row < 4; ++row)
                    for (unsigned col = 0; col < 4; ++col)
                        settings.worldToClip[row][col] = static_cast<float>(camera.viewProjection[row][col]);
                for (ID3D12Resource* copy : {gameOcclusion, gameBounce, gameReflection, gameShadows})
                    if (copy) Transition(handOver[handed++], copy, common, write);
                if (reflectionNormals) Transition(handOver[handed++], reflectionNormals, common, read);
                if (reflectionSpecular) Transition(handOver[handed++], reflectionSpecular, common, read);
                if (reflectionSource) Transition(handOver[handed++], reflectionSource, common, read);
                if (settings.nativeColor) Transition(handOver[handed++], nativeColor, common, read);
                if (ambientColor) Transition(handOver[handed++], ambientColor, common, read);
                if (handed) list->ResourceBarrier(handed, handOver);
                traced = scene_.Trace(list, depth_.Get(), color_.Get(), matrix, width_, height_, settings,
                    gameOcclusion, gameBounce, gameReflection, gameShadows, reflectionNormals, nativeColor, reflectionSpecular,
                    reflectionSource, ambientColor);
            } catch (const std::runtime_error& error) {
                static unsigned reported = 0;
                if (reported++ < 5) Log("Trace failed: %s", error.what());
                LogDeviceRemoved();
            }
            for (unsigned i = 0; i < handed; ++i)
                std::swap(handOver[i].Transition.StateBefore, handOver[i].Transition.StateAfter);
            if (handed) list->ResourceBarrier(handed, handOver);
            if (wine_ && traced) {
                if (rtForGame && rtView != 3) CopyFromUav(list, fsr_link::Occlusion);
                if (bounceForGame && rtView != 3) CopyFromUav(list, fsr_link::Bounce);
                if (reflectionForGame && rtView != 3) CopyFromUav(list, fsr_link::Reflection);
                if (lampShadows) CopyFromUav(list, fsr_link::LampShadows);
            }
        }

        if (diffuseOnly) {
            Transition(barriers[0], color_.Get(), read, write);
            Transition(barriers[1], depth_.Get(), read, write);
            Transition(barriers[2], motion_.Get(), read, write);
            list->ResourceBarrier(3, barriers);
            finishTiming();
            SubmitList(value);
            shared_->diffuseReady = traced;
            pendingDiffuseCpuMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            return;
        }

        // Repack the active FSR rectangle only after DXR has consumed full-size depth and colour.
        if ((shared_->effects & 128) && !rtView && scene_.Pressure() >= 0.5f) {
            unsigned numerator = scene_.Pressure() >= 0.8f ? 6 : 7;
            prepare.inputWidth = std::max(1u, width_ * numerator / 8);
            prepare.inputHeight = std::max(1u, height_ * numerator / 8);
            Transition(barriers[0], sharedColor, common, read);
            Transition(barriers[1], sharedDepth, common, read);
            Transition(barriers[2], sharedMotion, common, read);
            Transition(barriers[3], sharedSpecular, common, read);
            Transition(barriers[4], color_.Get(), read, write);
            Transition(barriers[5], depth_.Get(), read, write);
            Transition(barriers[6], motion_.Get(), read, write);
            list->ResourceBarrier(8, barriers);
            list->SetDescriptorHeaps(1, heaps);
            list->SetComputeRootSignature(rootSignature_.Get());
            list->SetComputeRoot32BitConstants(0, sizeof(prepare) / 4, &prepare, 0);
            list->SetComputeRootDescriptorTable(1, Gpu(SharedColorRead));
            list->SetComputeRootDescriptorTable(2, Gpu(ColorWrite));
            list->SetPipelineState(prepare_.Get());
            list->Dispatch((prepare.inputWidth + 7) / 8, (prepare.inputHeight + 7) / 8, 1);
            for (unsigned i = 0; i < 7; ++i) std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
            list->ResourceBarrier(8, barriers);
        }
        const Upscaler::Frame inputFrame{prepare.inputWidth, prepare.inputHeight, outputWidth_, outputHeight_,
            float(camera.nearPlane), float(camera.farPlane), float(camera.verticalFov),
            frameTime > 0 && frameTime < 250 ? frameTime : 1000.0f / 60, sharpness, reset,
            jitterX * prepare.inputWidth / width_, jitterY * prepare.inputHeight / height_};
        upscaler_.Dispatch(list, color_.Get(), depth_.Get(), motion_.Get(), upscaled_.Get(), reactive_.Get(), inputFrame);

        Transition(barriers[0], upscaled_.Get(), write, read);
        Transition(barriers[1], sharedOutput, common, write);
        Transition(barriers[2], color_.Get(), read, write);
        prepare.fog = fog && traced && scene_.Fog();
        if (prepare.fog) {
            Read(Descriptor(FogTable + slot_ * 4 + 1), scene_.Fog(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            Transition(barriers[3], scene_.Fog(), write, read);
        }
        list->ResourceBarrier(prepare.fog ? 4 : 3, barriers);

        // FSR set its own descriptor heap and root signature
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(rootSignature_.Get());
        list->SetComputeRoot32BitConstants(0, sizeof(prepare) / 4, &prepare, 0);
        list->SetComputeRootDescriptorTable(1, Gpu(prepare.fog ? Descriptor(FogTable + slot_ * 4) : UpscaledRead));
        list->SetComputeRootDescriptorTable(2, Gpu(SharedOutputWrite));
        list->SetPipelineState(finish_.Get());
        list->Dispatch((outputWidth_ + 7) / 8, (outputHeight_ + 7) / 8, 1);
        if (rtView && (traced || reuseDiffuseView)) scene_.Show(list, sharedOutput, outputWidth_, outputHeight_, rtView);

        const bool generate = !rtView && (shared_->effects & 256) && sharedTextures_[fsr_link::Generated];
        if (generate) {
            auto* generated = WriteTarget(fsr_link::Generated);
            Transition(barriers[0], sharedOutput, write, read);
            Transition(barriers[1], generated, common, write);
            list->ResourceBarrier(2, barriers);
            shared_->generated = upscaler_.Generate(device_.Get(), list, sharedOutput, depth_.Get(), motion_.Get(),
                generated, inputFrame, camera, frames_ + 1);
            if (upscaler_.lastGenerated != frames_ + 1) {
                static unsigned warnings = 0;
                if (warnings++ < 3) Log("Frame generation unavailable for this frame, presenting the real frame only");
            }
            Transition(barriers[0], generated, write, common);
            list->ResourceBarrier(1, barriers);
            if (shared_->generated) CopyFromUav(list, fsr_link::Generated);
        }
        Transition(barriers[0], upscaled_.Get(), read, write);
        Transition(barriers[1], sharedOutput, generate ? read : write, common);
        Transition(barriers[2], depth_.Get(), read, write);
        Transition(barriers[3], motion_.Get(), read, write);
        if (prepare.fog) Transition(barriers[4], scene_.Fog(), read, write);
        list->ResourceBarrier(prepare.fog ? 5 : 4, barriers);
        CopyFromUav(list, fsr_link::Output);
        finishTiming();
        SubmitList(value);
        previous_ = camera;
        previousJitter_[0] = jitterX;
        previousJitter_[1] = jitterY;
        hasPrevious_ = true;
        if (frames_++ == 0) Log("First frame evaluated");

        const double cpu = pendingDiffuseCpuMs_ + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        pendingDiffuseCpuMs_ = 0;
        statsCpu_ += cpu;
        statsCpuMax_ = std::max(statsCpuMax_, cpu);
        if (++statsFrames_ >= StatsFrames) {
            Log("Over %u frames: GPU %.3f ms on average, %.3f at most; helper CPU %.3f ms on average, %.3f at most; %u passthrough",
                statsFrames_, statsGpuFrames_ ? statsGpu_ / statsGpuFrames_ : 0.0, statsGpuMax_, statsCpu_ / statsFrames_,
                statsCpuMax_, statsPassthrough_);
            statsFrames_ = statsGpuFrames_ = statsPassthrough_ = 0;
            statsCpu_ = statsCpuMax_ = statsGpu_ = statsGpuMax_ = 0;
        }
    }
};

HANDLE HandleFromArgument(const wchar_t* argument)
{
    wchar_t* end = nullptr;
    errno = 0;
    const auto value = std::wcstoull(argument, &end, 10);
    if (errno || end == argument || *end || !value || value > UINT32_MAX) {
        throw std::runtime_error("Expected handles inherited from the 32-bit plugin");
    }
    // Handles of a 32-bit process are sign-extended 32-bit values
    return reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(static_cast<std::int32_t>(value)));
}

int Serve(wchar_t** arguments, int count)
{
    Server server(HandleFromArgument(arguments[0]), HandleFromArgument(arguments[1]), HandleFromArgument(arguments[2]),
        HandleFromArgument(arguments[3]), count > 4 ? HandleFromArgument(arguments[4]) : nullptr);
    return server.Run();
}
