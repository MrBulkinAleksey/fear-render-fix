#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <ffx_api.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_upscale.h>
#include <ffx_framegeneration.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdarg>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "fsr_camera.hpp"
#include "fsr_link.hpp"
#include "process_memory.hpp"
// Before the anonymous namespace fsr_server.hpp is included in: it brings standard headers of its own
#include "rt_server.hpp"

namespace {

using Microsoft::WRL::ComPtr;

struct InputHeader {
    char signature[8];
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t outputWidth;
    std::uint32_t outputHeight;
    float cameraNear;
    float cameraFar;
    float verticalFov;
    float frameTime;
};
static_assert(sizeof(InputHeader) == 40);

void Check(HRESULT result, const char* operation)
{
    if (SUCCEEDED(result)) return;
    char error[128];
    std::snprintf(error, sizeof(error), "%s failed (0x%08lX)", operation, static_cast<unsigned long>(result));
    throw std::runtime_error(error);
}

void CheckFfx(ffxReturnCode_t result, const char* operation)
{
    if (result != FFX_API_RETURN_OK) throw std::runtime_error(std::string(operation) + " failed (" + std::to_string(result) + ")");
}

void ValidateHeader(const InputHeader& header)
{
    if (!header.width || !header.height || header.outputWidth < header.width || header.outputHeight < header.height ||
        header.outputWidth > fsr_live::MaxOutputExtent || header.outputHeight > fsr_live::MaxOutputExtent ||
        !std::isfinite(header.cameraNear) || header.cameraNear <= 0 || !std::isfinite(header.cameraFar) ||
        (header.cameraFar != 0 && header.cameraFar <= header.cameraNear) ||
        !std::isfinite(header.verticalFov) || header.verticalFov <= 0 || header.verticalFov >= 3.14f ||
        !std::isfinite(header.frameTime) || header.frameTime <= 0 || header.frameTime > 250) {
        throw std::runtime_error("Invalid size or camera settings in the capture");
    }
}

InputHeader ReadHeader(std::ifstream& file, const std::filesystem::path& path)
{
    InputHeader header{};
    if (!file.read(reinterpret_cast<char*>(&header), sizeof(header)) || std::string_view(header.signature, 8) != "FEARFSR1") {
        throw std::runtime_error("Expected a FEARFSR1 capture file");
    }
    ValidateHeader(header);
    const std::uint64_t bytes = sizeof(header) + 2ull * header.width * header.height * 16;
    if (std::filesystem::file_size(path) != bytes) throw std::runtime_error("Capture payload does not match its dimensions");
    return header;
}

struct Device {
    ComPtr<ID3D12Device> api;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t serial = 0;

    Device()
    {
        Check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(api.GetAddressOf())), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Check(api->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf())), "CreateCommandQueue");
        Check(api->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(allocator.GetAddressOf())), "CreateCommandAllocator");
        Check(api->CreateCommandList(0, queueDesc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())), "CreateCommandList");
        Check(api->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())), "CreateFence");
    }

    void Submit()
    {
        Check(list->Close(), "Close command list");
        ID3D12CommandList* commands[] = {list.Get()};
        queue->ExecuteCommandLists(1, commands);
        Check(queue->Signal(fence.Get(), ++serial), "Signal fence");
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) throw std::runtime_error("CreateEvent failed");
        const HRESULT armed = fence->SetEventOnCompletion(serial, event);
        const DWORD waited = SUCCEEDED(armed) ? WaitForSingleObject(event, 60000) : WAIT_FAILED;
        CloseHandle(event);
        Check(armed, "SetEventOnCompletion");
        if (waited != WAIT_OBJECT_0) throw std::runtime_error("The GPU did not complete the replay frame");
    }

    void Reset()
    {
        Check(allocator->Reset(), "Reset command allocator");
        Check(list->Reset(allocator.Get(), nullptr), "Reset command list");
    }

    ComPtr<ID3D12Resource> Resource(D3D12_HEAP_TYPE heap, const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES state) const
    {
        const D3D12_HEAP_PROPERTIES properties{heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        ComPtr<ID3D12Resource> resource;
        Check(api->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
            IID_PPV_ARGS(resource.GetAddressOf())), "CreateCommittedResource");
        return resource;
    }
};

struct Texture {
    ComPtr<ID3D12Resource> image;
    ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_RESOURCE_STATES state;
    UINT rows = 0;
    UINT64 rowBytes = 0;

    Texture(const Device& gpu, std::uint32_t width, std::uint32_t height, DXGI_FORMAT format, bool output)
        : state(output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST)
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = output ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        image = gpu.Resource(D3D12_HEAP_TYPE_DEFAULT, desc, state);

        UINT64 bytes = 0;
        gpu.api->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &bytes);
        D3D12_RESOURCE_DESC transfer{};
        transfer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        transfer.Width = bytes;
        transfer.Height = 1;
        transfer.DepthOrArraySize = 1;
        transfer.MipLevels = 1;
        transfer.SampleDesc.Count = 1;
        transfer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        buffer = gpu.Resource(output ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_UPLOAD, transfer,
            output ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ);
    }

    void Transition(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES next)
    {
        if (next == state) return;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {image.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, next};
        list->ResourceBarrier(1, &barrier);
        state = next;
    }

    void Copy(ID3D12GraphicsCommandList* list, bool upload)
    {
        D3D12_TEXTURE_COPY_LOCATION texture{};
        texture.pResource = image.Get();
        texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION linear{};
        linear.pResource = buffer.Get();
        linear.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        linear.PlacedFootprint = footprint;
        list->CopyTextureRegion(upload ? &texture : &linear, 0, 0, 0, upload ? &linear : &texture, nullptr);
    }

    template<typename FillRow>
    void UploadRows(ID3D12GraphicsCommandList* list, FillRow fill)
    {
        D3D12_RANGE noRead{0, 0};
        void* mapped = nullptr;
        Check(buffer->Map(0, &noRead, &mapped), "Map upload texture");
        auto* bytes = static_cast<char*>(mapped) + footprint.Offset;
        for (UINT row = 0; row < rows; ++row) {
            fill(row, bytes + std::size_t(row) * footprint.Footprint.RowPitch);
        }
        buffer->Unmap(0, nullptr);
        Transition(list, D3D12_RESOURCE_STATE_COPY_DEST);
        Copy(list, true);
        Transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    void Upload(ID3D12GraphicsCommandList* list, std::ifstream& file)
    {
        UploadRows(list, [&](UINT, char* destination) { file.read(destination, static_cast<std::streamsize>(rowBytes)); });
        if (!file) throw std::runtime_error("Unexpected end of texture data");
    }

    void Upload(ID3D12GraphicsCommandList* list, std::span<const std::byte> source)
    {
        if (source.size() != rows * rowBytes) throw std::runtime_error("Decoded input has the wrong size");
        UploadRows(list, [&](UINT row, char* destination) {
            std::memcpy(destination, source.data() + row * rowBytes, rowBytes);
        });
    }

    void SaveBitmap(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height)
    {
        std::ofstream file(path, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot open output bitmap");
        const DWORD size = width * height * 4;
        const DWORD base = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        const BITMAPFILEHEADER bitmap{0x4d42, base + size, 0, 0, base};
        const BITMAPINFOHEADER info{sizeof(BITMAPINFOHEADER), LONG(width), -LONG(height), 1, 32, BI_RGB, size, 0, 0, 0, 0};
        file.write(reinterpret_cast<const char*>(&bitmap), sizeof(bitmap)).write(reinterpret_cast<const char*>(&info), sizeof(info));
        std::vector<unsigned char> bgra(width * 4);
        void* mapped = nullptr;
        Check(buffer->Map(0, nullptr, &mapped), "Map replay output");
        const auto* pixels = static_cast<const unsigned char*>(mapped) + footprint.Offset;
        for (UINT y = 0; y < height && file; ++y) {
            const auto* rgba = pixels + std::size_t(y) * footprint.Footprint.RowPitch;
            for (UINT x = 0; x < width * 4; x += 4) {
                bgra[x] = rgba[x + 2];
                bgra[x + 1] = rgba[x + 1];
                bgra[x + 2] = rgba[x];
                bgra[x + 3] = 255;
            }
            file.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(bgra.size()));
        }
        const D3D12_RANGE noWrite{0, 0};
        buffer->Unmap(0, &noWrite);
        file.close();
        if (!file) throw std::runtime_error("Cannot write output bitmap");
    }
};

struct Upscaler {
    HMODULE module = nullptr;
    struct {
        PfnFfxCreateContext CreateContext = nullptr;
        PfnFfxDestroyContext DestroyContext = nullptr;
        PfnFfxConfigure Configure = nullptr;
        PfnFfxQuery Query = nullptr;
        PfnFfxDispatch Dispatch = nullptr;
    } api;
    ffxContext context = nullptr, generation = nullptr;
    bool generationFailed = false;
    std::uint64_t lastGenerated = 0;
    unsigned maxWidth = 0, maxHeight = 0;

    ~Upscaler()
    {
        Destroy();
        if (module) FreeLibrary(module);
    }

    template<typename Function>
    void LoadExport(Function& function, const char* name)
    {
        function = reinterpret_cast<Function>(GetProcAddress(module, name));
        if (!function) throw std::runtime_error(std::string("amd_fidelityfx_loader_dx12.dll is missing ") + name);
    }

    void Load()
    {
        wchar_t executable[MAX_PATH];
        const DWORD length = GetModuleFileNameW(nullptr, executable, MAX_PATH);
        if (!length || length >= MAX_PATH) throw std::runtime_error("Cannot locate the FSR runtime directory");
        const auto directory = std::filesystem::path(executable).parent_path();
        if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) {
            throw std::runtime_error("Cannot set the DLL search path");
        }
        const auto runtime = directory / L"amd_fidelityfx_loader_dx12.dll";
        module = LoadLibraryExW(runtime.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module) Check(HRESULT_FROM_WIN32(GetLastError()), "Load amd_fidelityfx_loader_dx12.dll");
        LoadExport(api.CreateContext, "ffxCreateContext");
        LoadExport(api.DestroyContext, "ffxDestroyContext");
        LoadExport(api.Configure, "ffxConfigure");
        LoadExport(api.Query, "ffxQuery");
        LoadExport(api.Dispatch, "ffxDispatch");
    }

    // A context for render size up to width x height and output up to outputWidth x outputHeight, on the advertised
    // FSR 3.1 provider. Load first.
    void Create(ID3D12Device* device, std::uint32_t width, std::uint32_t height, std::uint32_t outputWidth,
        std::uint32_t outputHeight, bool infiniteDepth)
    {
        Destroy();
        std::uint64_t count = 0;
        ffxQueryDescGetVersions versions{};
        versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        versions.device = device;
        versions.outputCount = &count;
        CheckFfx(api.Query(nullptr, &versions.header), "Query FSR versions");
        if (count == 0 || count > 128) throw std::runtime_error("No usable FSR version list for this GPU");
        std::vector<std::uint64_t> ids(count);
        std::vector<const char*> names(count);
        versions.versionIds = ids.data();
        versions.versionNames = names.data();
        CheckFfx(api.Query(nullptr, &versions.header), "Read FSR versions");
        std::uint64_t id = 0;
        for (std::size_t i = 0; i < count && i < ids.size(); ++i) {
            const std::string_view name = names[i] ? names[i] : "";
            std::printf("Available FSR provider: %s\n", names[i] ? names[i] : "unknown");
            if (!id && name.find("3.1.") != std::string_view::npos) id = ids[i];
        }
        if (!id) throw std::runtime_error("The runtime did not advertise an FSR 3.1 provider");

        ffxOverrideVersion overrideVersion{};
        overrideVersion.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        overrideVersion.versionId = id;
        ffxCreateBackendDX12Desc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.header.pNext = &overrideVersion.header;
        backend.device = device;
        ffxCreateContextDescUpscale create{};
        create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        create.header.pNext = &backend.header;
        maxWidth = width;
        maxHeight = height;
        create.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
        if (infiniteDepth) create.flags |= FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
        create.maxRenderSize = {width, height};
        create.maxUpscaleSize = {outputWidth, outputHeight};
        CheckFfx(api.CreateContext(&context, &create.header, nullptr), "Create FSR 3.1 context");

        ffxQueryGetProviderVersion actual{};
        actual.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        CheckFfx(api.Query(&context, &actual.header), "Query active FSR provider");
        if (actual.versionId != id) throw std::runtime_error("The runtime selected a different FSR provider");
        std::printf("Active FSR provider: %s\n", actual.versionName ? actual.versionName : "FSR 3.1");
    }

    void Destroy()
    {
        if (generation) api.DestroyContext(&generation, nullptr);
        generation = nullptr;
        generationFailed = false;
        lastGenerated = 0;
        if (context) api.DestroyContext(&context, nullptr);
        context = nullptr;
    }

    void Initialize(ID3D12Device* device, const InputHeader& capture)
    {
        Load();
        Create(device, capture.width, capture.height, capture.outputWidth, capture.outputHeight, capture.cameraFar == 0);
    }

    struct Frame {
        std::uint32_t width, height, outputWidth, outputHeight;
        float cameraNear, cameraFar, verticalFov, frameTime, sharpness;
        bool reset;
        float jitterX = 0, jitterY = 0; // render pixels the scene was shifted by, x right and y down
    };

#include "fsr_generation.inl"

    // Color, depth and motion in the compute read state, output in the unordered access state
    // reactive, if given: FSR's reactive mask (R8, render size) in the unordered-access state
    void Dispatch(ID3D12GraphicsCommandList* command, ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* motion,
        ID3D12Resource* output, ID3D12Resource* reactive, const Frame& frame)
    {
        ffxDispatchDescUpscale dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        dispatch.commandList = command;
        dispatch.color = ffxApiGetResourceDX12(color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.motionVectors = ffxApiGetResourceDX12(motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.output = ffxApiGetResourceDX12(output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        if (reactive) dispatch.reactive = ffxApiGetResourceDX12(reactive, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatch.renderSize = {frame.width, frame.height};
        dispatch.upscaleSize = {frame.outputWidth, frame.outputHeight};
        dispatch.motionVectorScale = {1.0f, 1.0f};
        dispatch.jitterOffset = {frame.jitterX, frame.jitterY};
        dispatch.enableSharpening = frame.sharpness > 0;
        dispatch.sharpness = frame.sharpness;
        dispatch.preExposure = 1.0f;
        dispatch.frameTimeDelta = frame.frameTime;
        dispatch.cameraNear = frame.cameraNear;
        dispatch.cameraFar = frame.cameraFar == 0 ? 1e8f : frame.cameraFar;
        dispatch.cameraFovAngleVertical = frame.verticalFov;
        dispatch.viewSpaceToMetersFactor = 1.0f;
        dispatch.reset = frame.reset;
        CheckFfx(api.Dispatch(&context, &dispatch.header), "Dispatch FSR 3.1");
    }

    void Dispatch(ID3D12GraphicsCommandList* command, const InputHeader& capture, const Texture& color,
        const Texture& depth, const Texture& motion, const Texture& output, bool reset)
    {
        Dispatch(command, color.image.Get(), depth.image.Get(), motion.image.Get(), output.image.Get(), nullptr,
            {capture.width, capture.height, capture.outputWidth, capture.outputHeight, capture.cameraNear, capture.cameraFar,
                capture.verticalFov, capture.frameTime, 0.0f, reset});
    }
};

#include "fsr_server.hpp"

template<typename UploadFrame>
void Replay(const InputHeader& capture, const std::filesystem::path& outputPath, UploadFrame upload)
{
    using Clock = std::chrono::steady_clock;
    Device gpu;
    Texture color(gpu, capture.width, capture.height, DXGI_FORMAT_R8G8B8A8_UNORM, false);
    Texture depth(gpu, capture.width, capture.height, DXGI_FORMAT_R32_FLOAT, false);
    Texture motion(gpu, capture.width, capture.height, DXGI_FORMAT_R32G32_FLOAT, false);
    Texture output(gpu, capture.outputWidth, capture.outputHeight, DXGI_FORMAT_R8G8B8A8_UNORM, true);

    Upscaler fsr;
    fsr.Initialize(gpu.api.Get(), capture);
    for (unsigned frame = 0; frame < 2; ++frame) {
        if (frame != 0) gpu.Reset();
        auto* command = gpu.list.Get();
        const auto start = Clock::now();
        upload(frame, command, color, depth, motion);
        const auto uploaded = Clock::now();
        output.Transition(command, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        fsr.Dispatch(command, capture, color, depth, motion, output, frame == 0);
        output.Transition(command, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (frame == 1) output.Copy(command, false);
        gpu.Submit();
        using Milliseconds = std::chrono::duration<double, std::milli>;
        std::printf("FSR frame %u: prepare %.2f ms, dispatch and wait %.2f ms\n", frame + 1,
            Milliseconds(uploaded - start).count(), Milliseconds(Clock::now() - uploaded).count());
    }
    output.SaveBitmap(outputPath, capture.outputWidth, capture.outputHeight);
    std::printf("Replayed two frames: %ux%u to %ux%u\n", capture.width, capture.height, capture.outputWidth, capture.outputHeight);
}

struct MappingView {
    const std::byte* bytes;

    explicit MappingView(HANDLE mapping, SIZE_T size)
        : bytes(static_cast<const std::byte*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size)))
    {
        if (!bytes) throw std::runtime_error("Cannot read the live input mapping");
    }
    ~MappingView() { UnmapViewOfFile(bytes); }
    MappingView(const MappingView&) = delete;
    MappingView& operator=(const MappingView&) = delete;
};

void CheckLiveDecoder()
{
    struct {
        fsr_live::Input header;
        std::array<std::byte, 2 * 2 * 4 * 2 * fsr_live::FrameCount> pixels;
    } pair{};
    auto& header = pair.header;
    header.width = header.height = 2;
    for (unsigned i = 0; i < fsr_live::FrameCount; ++i) {
        auto& c = header.camera[i];
        for (unsigned row = 0; row < 3; ++row) c.objectToWorld[row][row] = 1;
        c.objectToClip[0][0] = c.objectToClip[1][1] = 2;
        c.objectToClip[0][3] = i == 0 ? 0 : -2;
        c.objectToClip[2][2] = c.objectToClip[3][2] = 1;
        c.objectToClip[2][3] = -1;
        c.clipDepthScale = 255;
        auto* color = pair.pixels.data() + fsr_live::FrameOffset(header, i);
        color[0] = std::byte{10};
        color[1] = std::byte{20};
        color[2] = std::byte{30};
        color[fsr_live::ImageBytes(header) + 2] = std::byte{1};
    }
    const auto previous = fsr_live::RecoverCamera(header.camera[0]);
    const auto current = fsr_live::RecoverCamera(header.camera[1]);
    fsr_live::DecodedFrame frame(header.width, header.height);
    frame.Decode(header, pair.pixels.data(), 1, current, &previous);
    if (!fsr_live::SameProjection(current, previous) || current.nearPlane != 1 || current.farPlane != 0 ||
        frame.color[0] != 0xff0a141eu || frame.depth[0] != 0.5f || frame.depth[1] != 1.0f ||
        std::abs(frame.motion[0][0] - 1) > 1e-6f || std::abs(frame.motion[0][1]) > 1e-6f) {
        throw std::runtime_error("Live input decoder check failed");
    }
    std::puts("Live input decoder verified");
}

void ReplayLive(const wchar_t* mappingArgument, const std::filesystem::path& outputPath)
{
    wchar_t* end = nullptr;
    errno = 0;
    const auto handleNumber = std::wcstoull(mappingArgument, &end, 10);
    if (errno || end == mappingArgument || *end || !handleNumber || handleNumber > UINT32_MAX) {
        throw std::runtime_error("Expected an inherited mapping handle from the 32-bit plugin");
    }
    const auto mapping = reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(static_cast<std::int32_t>(handleNumber)));
    fsr_live::Input input{};
    {
        const MappingView header(mapping, sizeof(input));
        std::memcpy(&input, header.bytes, sizeof(input));
    }
    if (input.magic != fsr_live::Magic || !fsr_live::ValidSize(input.width, input.height)) {
        throw std::runtime_error("Invalid live input header");
    }
    const MappingView view(mapping, fsr_live::MappingBytes(input));
    CloseHandle(mapping);
    const auto* pixels = view.bytes + sizeof(input);
    const auto previous = fsr_live::RecoverCamera(input.camera[0]);
    const auto current = fsr_live::RecoverCamera(input.camera[1]);
    if (!fsr_live::SameProjection(current, previous)) throw std::runtime_error("Live camera projection changed between frames");
    const InputHeader capture{{}, input.width, input.height, fsr_live::QualityExtent(input.width), fsr_live::QualityExtent(input.height),
        static_cast<float>(current.nearPlane), static_cast<float>(current.farPlane),
        static_cast<float>(current.verticalFov), input.frameTime};
    ValidateHeader(capture);
    fsr_live::DecodedFrame decoded(input.width, input.height);
    Replay(capture, outputPath, [&](unsigned frame, ID3D12GraphicsCommandList* command, Texture& color, Texture& depth, Texture& motion) {
        decoded.Decode(input, pixels, frame, frame == 0 ? previous : current, frame == 0 ? nullptr : &previous);
        color.Upload(command, std::as_bytes(std::span(decoded.color)));
        depth.Upload(command, std::as_bytes(std::span(decoded.depth)));
        motion.Upload(command, std::as_bytes(std::span(decoded.motion)));
    });
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    try {
        if (argc == 2 && std::wstring_view(argv[1]) == L"--check-runtime") {
            Upscaler fsr;
            fsr.Load();
            std::puts("FidelityFX API exports verified");
            CheckLiveDecoder();
            return 0;
        }
        if ((argc == 6 || argc == 7) && std::wstring_view(argv[1]) == L"--serve") return Serve(argv + 2, argc - 2);
        const bool liveReplay = argc == 4 && std::wstring_view(argv[1]) == L"--live-input";
        if (argc != 3 && !liveReplay) {
            std::fprintf(stderr, "Usage: FEAR.FsrReplay.exe <capture.ffsr> <output.bmp>\n");
            return 2;
        }
        const std::filesystem::path outputPath = argv[argc - 1];
        if (outputPath.extension() != L".bmp") throw std::runtime_error("Use a .bmp output path");
        if (liveReplay) {
            ReplayLive(argv[2], outputPath);
            return 0;
        }
        const std::filesystem::path input = argv[1];
        std::ifstream file(input, std::ios::binary);
        const auto capture = ReadHeader(file, input);
        Replay(capture, outputPath, [&](unsigned, ID3D12GraphicsCommandList* command, Texture& color, Texture& depth, Texture& motion) {
            color.Upload(command, file);
            depth.Upload(command, file);
            motion.Upload(command, file);
        });
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
