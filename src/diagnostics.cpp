#define WIN32_LEAN_AND_MEAN
#define CINTERFACE
#define COBJMACROS
#include "live_server.hpp"
#include <windows.h>
#include <d3d9.h>

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cwchar>

#include "shader_bytecode.hpp"
#include "surface_dump.hpp"

namespace {

constexpr wchar_t LogName[] = L"FEAR.RenderDiagnostics.log";
constexpr wchar_t CaptureRequestName[] = L"FEAR.RenderDiagnostics.request";
constexpr unsigned MaxEvents = 512;

enum class EventKind { BackBuffer, RenderTarget, DepthStencil, Texture, CopySource, CopyDestination };

struct Event {
    EventKind kind;
    unsigned slot;
    const void* resource;
    D3DSURFACE_DESC desc;
};

struct DepthSample {
    shader_bytecode::Metadata shader;
    const void* resource = nullptr;
    surface_dump::Snapshot snapshot;
    int srgb = -1;
    bool hasScreenRes = false;
    bool hasNearPlane = false;
    bool hasFarPlane = false;
    bool hasClipDepthScale = false;
    float screenRes[4]{};
    float nearPlane[4]{};
    float farPlane[4]{};
    float clipDepthScale[4]{};
};

struct CachedShader {
    IDirect3DPixelShader9* shader = nullptr;
    shader_bytecode::Metadata metadata;
};

struct GeometryTransforms {
    shader_bytecode::Metadata shader;
    bool recorded = false;
    float objectToClip[4][4]{};
    float objectToWorld[3][4]{};
};

struct DepthEncoder {
    std::uint64_t shader = 0;
    float inverseScale = 0.0f;
};

HANDLE logFile = INVALID_HANDLE_VALUE;
HMODULE pluginModule = nullptr;
wchar_t captureRequestPath[MAX_PATH]{};
IDirect3DDevice9Vtbl original;
SRWLOCK captureLock = SRWLOCK_INIT;
std::atomic<bool> capturing = false;
IDirect3DDevice9* capturedDevice = nullptr;
const void* captureBackBuffer = nullptr;
UINT backBufferWidth = 0;
UINT backBufferHeight = 0;
DepthSample depthSample;
GeometryTransforms geometryTransforms;
DepthEncoder depthEncoder;
surface_dump::Snapshot sceneCopy;
std::array<CachedShader, 256> shaderCache;
unsigned nextShader = 0;
Event events[MaxEvents];
unsigned captureId = 0;
unsigned eventCount = 0;
unsigned droppedEvents = 0;
unsigned endSceneCount = 0;
ULONGLONG nextRequestCheck = 0;
bool presentObserved = false;
bool keyWasDown = false;
bool requestSeen = false;

using live_server::SiblingPath;

void Log(const char* format, ...)
{
    char line[1024];
    SYSTEMTIME time;
    GetLocalTime(&time);
    int prefix = std::snprintf(line, sizeof(line), "[%02u:%02u:%02u.%03u] [Render] ",
        unsigned(time.wHour), unsigned(time.wMinute), unsigned(time.wSecond), unsigned(time.wMilliseconds));
    if (prefix < 0 || static_cast<size_t>(prefix) >= sizeof(line) - 2) return;

    va_list args;
    va_start(args, format);
    const size_t available = sizeof(line) - static_cast<size_t>(prefix) - 2;
    const int size = std::vsnprintf(line + prefix, available, format, args);
    va_end(args);
    if (size < 0) return;

    size_t length = prefix + (static_cast<size_t>(size) < available ? size : available - 1);
    line[length++] = '\r';
    line[length++] = '\n';
    DWORD written;
    WriteFile(logFile, line, static_cast<DWORD>(length), &written, nullptr);
}

const char* EventName(EventKind kind)
{
    switch (kind) {
    case EventKind::BackBuffer:       return "backbuffer";
    case EventKind::RenderTarget:    return "render-target";
    case EventKind::DepthStencil:    return "depth-stencil";
    case EventKind::Texture:         return "sampled-texture";
    case EventKind::CopySource:      return "copy-source";
    case EventKind::CopyDestination: return "copy-destination";
    }
    return "unknown";
}

void Record(EventKind kind, const void* resource, unsigned slot, const D3DSURFACE_DESC& desc)
{
    if (eventCount == MaxEvents) {
        ++droppedEvents;
        return;
    }
    events[eventCount++] = { kind, slot, resource, desc };
}

void RecordSurface(EventKind kind, IDirect3DSurface9* surface, unsigned slot = 0)
{
    if (!surface) return;
    D3DSURFACE_DESC desc{};
    if (SUCCEEDED(IDirect3DSurface9_GetDesc(surface, &desc))) Record(kind, surface, slot, desc);
}

bool BeginObservation(IDirect3DDevice9* device)
{
    if (!capturing.load(std::memory_order_relaxed)) return false;
    if (!TryAcquireSRWLockExclusive(&captureLock)) return false;
    if (capturedDevice == device) return true;
    ReleaseSRWLockExclusive(&captureLock);
    return false;
}

HRESULT WINAPI ObserveRenderTarget(IDirect3DDevice9* device, DWORD slot, IDirect3DSurface9* surface)
{
    const HRESULT result = original.SetRenderTarget(device, slot, surface);
    if (SUCCEEDED(result) && BeginObservation(device)) {
        RecordSurface(EventKind::RenderTarget, surface, slot);
        ReleaseSRWLockExclusive(&captureLock);
    }
    return result;
}

HRESULT WINAPI ObserveDepthStencil(IDirect3DDevice9* device, IDirect3DSurface9* surface)
{
    const HRESULT result = original.SetDepthStencilSurface(device, surface);
    if (SUCCEEDED(result) && BeginObservation(device)) {
        RecordSurface(EventKind::DepthStencil, surface);
        ReleaseSRWLockExclusive(&captureLock);
    }
    return result;
}

IDirect3DSurface9* TextureSurface(IDirect3DBaseTexture9* texture)
{
    if (!texture || IDirect3DBaseTexture9_GetType(texture) != D3DRTYPE_TEXTURE) return nullptr;
    IDirect3DSurface9* surface = nullptr;
    auto* texture2d = reinterpret_cast<IDirect3DTexture9*>(texture);
    return SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel(texture2d, 0, &surface)) ? surface : nullptr;
}

HRESULT WINAPI ObserveTexture(IDirect3DDevice9* device, DWORD slot, IDirect3DBaseTexture9* texture)
{
    const HRESULT result = original.SetTexture(device, slot, texture);
    if (FAILED(result) || !texture || !BeginObservation(device)) return result;

    if (auto* surface = TextureSurface(texture)) {
        D3DSURFACE_DESC desc{};
        // An RGB-packed depth buffer can look like an ordinary color render target.
        if (SUCCEEDED(IDirect3DSurface9_GetDesc(surface, &desc)) &&
            (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))) {
            bool seen = false;
            for (unsigned i = 0; i < eventCount && !seen; ++i) {
                const Event& event = events[i];
                seen = event.kind == EventKind::Texture && event.slot == slot && event.resource == surface;
            }
            if (!seen) Record(EventKind::Texture, surface, slot, desc);
        }
        IDirect3DSurface9_Release(surface);
    }
    ReleaseSRWLockExclusive(&captureLock);
    return result;
}

HRESULT WINAPI ObserveCopy(IDirect3DDevice9* device, IDirect3DSurface9* source, const RECT* sourceRect,
    IDirect3DSurface9* destination, const RECT* destinationRect, D3DTEXTUREFILTERTYPE filter)
{
    const HRESULT result = original.StretchRect(device, source, sourceRect, destination, destinationRect, filter);
    if (SUCCEEDED(result) && BeginObservation(device)) {
        RecordSurface(EventKind::CopySource, source);
        RecordSurface(EventKind::CopyDestination, destination);
        if (!sceneCopy.queued && source && destination && source != destination &&
            (source == captureBackBuffer || destination == captureBackBuffer)) {
            auto* otherSurface = source == captureBackBuffer ? destination : source;
            D3DSURFACE_DESC other{}, desc{};
            if (SUCCEEDED(IDirect3DSurface9_GetDesc(otherSurface, &other)) && other.Width >= backBufferWidth &&
                other.Height >= backBufferHeight && SUCCEEDED(IDirect3DSurface9_GetDesc(source, &desc))) {
                sceneCopy = surface_dump::Queue(device, source, desc);
            }
        }
        ReleaseSRWLockExclusive(&captureLock);
    }
    return result;
}

template <typename Shader>
shader_bytecode::Metadata GetBytecode(Shader* shader)
{
    static std::array<std::uint32_t, 16 * 1024> tokens;
    UINT bytes = 0;
    const auto validSize = [](UINT size) { return size && size <= sizeof(tokens) && size % sizeof(tokens[0]) == 0; };
    if (SUCCEEDED(shader->lpVtbl->GetFunction(shader, nullptr, &bytes)) && validSize(bytes) &&
        SUCCEEDED(shader->lpVtbl->GetFunction(shader, tokens.data(), &bytes)) && validSize(bytes)) {
        return shader_bytecode::Inspect(std::span(tokens).first(bytes / sizeof(tokens[0])));
    }
    return {};
}

shader_bytecode::Metadata GetPixelShaderMetadata(IDirect3DDevice9* device)
{
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return {};

    for (const auto& entry : shaderCache) {
        if (entry.shader == shader) {
            IDirect3DPixelShader9_Release(shader);
            return entry.metadata;
        }
        if (!entry.shader) break;
    }

    const auto metadata = GetBytecode(shader);
    auto& entry = shaderCache[nextShader++ % shaderCache.size()];
    if (entry.shader) IDirect3DPixelShader9_Release(entry.shader);
    entry = {shader, metadata};
    return metadata;
}

bool ReadShaderConstant(IDirect3DDevice9* device, int slot, float (&value)[4])
{
    return slot >= 0 && SUCCEEDED(IDirect3DDevice9_GetPixelShaderConstantF(device, slot, value, 1));
}

void SampleShaderDepth(IDirect3DDevice9* device, const shader_bytecode::Metadata& metadata)
{
    const bool preferred = metadata.hash == shader_bytecode::SikkmodShadowBlur;
    if (metadata.depthSampler < 0 || (depthSample.resource && !preferred)) return;

    IDirect3DBaseTexture9* texture = nullptr;
    if (FAILED(IDirect3DDevice9_GetTexture(device, metadata.depthSampler, &texture)) || !texture) return;
    IDirect3DSurface9* surface = TextureSurface(texture);
    IDirect3DBaseTexture9_Release(texture);
    if (!surface) return;

    D3DSURFACE_DESC desc{};
    if (SUCCEEDED(IDirect3DSurface9_GetDesc(surface, &desc))) {
        surface_dump::Release(depthSample.snapshot);
        depthSample = {};
        depthSample.resource = surface;
        depthSample.shader = metadata;
        depthSample.snapshot = surface_dump::Queue(device, surface, desc);
        DWORD srgb = 0;
        if (SUCCEEDED(IDirect3DDevice9_GetSamplerState(device, metadata.depthSampler, D3DSAMP_SRGBTEXTURE, &srgb))) {
            depthSample.srgb = srgb != 0;
        }
        depthSample.hasScreenRes = ReadShaderConstant(device, metadata.screenRes, depthSample.screenRes);
        depthSample.hasNearPlane = ReadShaderConstant(device, metadata.nearPlane, depthSample.nearPlane);
        depthSample.hasFarPlane = ReadShaderConstant(device, metadata.farPlane, depthSample.farPlane);
        // This shader reconstructs clip-space Z as dot(RGB, (1, 1/256, 1/65536)) * c0.x.
        if (preferred) depthSample.hasClipDepthScale = ReadShaderConstant(device, 0, depthSample.clipDepthScale);
    }
    IDirect3DSurface9_Release(surface);
}

void SampleGeometryTransforms(IDirect3DDevice9* device)
{
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    D3DSURFACE_DESC desc{};
    const HRESULT description = IDirect3DSurface9_GetDesc(target, &desc);
    IDirect3DSurface9_Release(target);
    if (FAILED(description) || desc.Width != backBufferWidth || desc.Height != backBufferHeight) return;

    IDirect3DVertexShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &shader)) || !shader) return;
    const auto metadata = GetBytecode(shader);
    IDirect3DVertexShader9_Release(shader);
    if (metadata.objectToClip < 0 || metadata.objectToWorld < 0) return;

    auto& transforms = geometryTransforms;
    transforms.shader = metadata;
    transforms.recorded = SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device,
        metadata.objectToClip, &transforms.objectToClip[0][0], 4)) &&
        SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, metadata.objectToWorld, &transforms.objectToWorld[0][0], 3));
}

void SampleDepthEncoder(IDirect3DDevice9* device)
{
    IDirect3DVertexShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &shader)) || !shader) return;
    const auto metadata = GetBytecode(shader);
    IDirect3DVertexShader9_Release(shader);
    if (metadata.hash != shader_bytecode::SikkmodBumpDepth && metadata.hash != shader_bytecode::SikkmodAlphaTestDepth) return;

    // These two vertex shaders multiply clip.z by c4.x before addressing the depth encoding textures.
    float value[4]{};
    if (SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, 4, value, 1))) {
        depthEncoder = {metadata.hash, value[0]};
    }
}

void ProbeDraw(IDirect3DDevice9* device)
{
    if (!BeginObservation(device)) return;
    const bool needDepth = depthSample.shader.hash != shader_bytecode::SikkmodShadowBlur;
    if (needDepth || !geometryTransforms.recorded || !depthEncoder.shader) {
        const auto metadata = GetPixelShaderMetadata(device);
        if (needDepth) SampleShaderDepth(device, metadata);
        if (!geometryTransforms.recorded && metadata.depthSampler >= 0 && metadata.hash != shader_bytecode::SikkmodShadowBlur) {
            SampleGeometryTransforms(device);
        }
        if (!depthEncoder.shader && metadata.depthEncodeRG && metadata.depthEncodeBA) SampleDepthEncoder(device);
    }
    ReleaseSRWLockExclusive(&captureLock);
}

HRESULT WINAPI ObserveDrawPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT start, UINT count)
{
    ProbeDraw(device);
    return original.DrawPrimitive(device, type, start, count);
}

HRESULT WINAPI ObserveDrawIndexedPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base,
    UINT minIndex, UINT vertices, UINT start, UINT count)
{
    ProbeDraw(device);
    return original.DrawIndexedPrimitive(device, type, base, minIndex, vertices, start, count);
}

HRESULT WINAPI ObserveDrawPrimitiveUP(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT count,
    const void* vertices, UINT stride)
{
    ProbeDraw(device);
    return original.DrawPrimitiveUP(device, type, count, vertices, stride);
}

HRESULT WINAPI ObserveDrawIndexedPrimitiveUP(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT minIndex,
    UINT vertices, UINT count, const void* indices, D3DFORMAT format, const void* data, UINT stride)
{
    ProbeDraw(device);
    return original.DrawIndexedPrimitiveUP(device, type, minIndex, vertices, count, indices, format, data, stride);
}

void StartCapture(IDirect3DDevice9* device, const char* source)
{
    eventCount = 0;
    droppedEvents = 0;
    ++captureId;
    capturedDevice = device;
    live_server::captureState.store(live_server::CaptureState::Capturing, std::memory_order_release);
    capturing.store(true, std::memory_order_relaxed);
    Log("status stage=capture-start id=%u source=%s", captureId, source);

    IDirect3DSurface9* surface;
    if (SUCCEEDED(IDirect3DDevice9_GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &surface))) {
        D3DSURFACE_DESC desc{};
        if (SUCCEEDED(IDirect3DSurface9_GetDesc(surface, &desc))) {
            captureBackBuffer = surface;
            backBufferWidth = desc.Width;
            backBufferHeight = desc.Height;
            Record(EventKind::BackBuffer, surface, 0, desc);
        }
        IDirect3DSurface9_Release(surface);
    }
    if (SUCCEEDED(IDirect3DDevice9_GetRenderTarget(device, 0, &surface))) {
        RecordSurface(EventKind::RenderTarget, surface);
        IDirect3DSurface9_Release(surface);
    }
    if (SUCCEEDED(IDirect3DDevice9_GetDepthStencilSurface(device, &surface))) {
        RecordSurface(EventKind::DepthStencil, surface);
        IDirect3DSurface9_Release(surface);
    }
}

bool SaveSnapshot(surface_dump::Snapshot& snapshot, const live_server::Artifact& artifact)
{
    if (!snapshot.queued) return false;
    wchar_t path[MAX_PATH];
    const unsigned process = GetCurrentProcessId();
    const auto* role = artifact.name.data();
    const HRESULT saved = live_server::SnapshotPath(pluginModule, captureId, artifact, path)
        ? surface_dump::WriteBitmap(snapshot, path) : E_FAIL;
    if (SUCCEEDED(saved)) {
        Log("snapshot role=%s width=%u height=%u format=0x%08X file=FEAR.RenderDiagnostics.capture-%u-%u-%s.bmp",
            role, snapshot.desc.Width, snapshot.desc.Height, unsigned(snapshot.desc.Format), process, captureId, role);
    } else {
        Log("snapshot role=%s width=%u height=%u format=0x%08X hresult=0x%08X",
            role, snapshot.desc.Width, snapshot.desc.Height, unsigned(snapshot.desc.Format), unsigned(saved));
    }
    surface_dump::Release(snapshot);
    return SUCCEEDED(saved);
}

template <size_t Registers>
void LogTransform(const char* name, std::uint64_t shader, int firstRegister, const float (&values)[Registers][4])
{
    for (unsigned i = 0; i < Registers; ++i) {
        Log("geometry-transform name=%s shader=0x%016llX register=%d value=%.9g,%.9g,%.9g,%.9g", name,
            static_cast<unsigned long long>(shader), firstRegister + static_cast<int>(i),
            values[i][0], values[i][1], values[i][2], values[i][3]);
    }
}

void FinishCapture(IDirect3DDevice9* device, const char* boundary)
{
    capturing.store(false, std::memory_order_relaxed);
    surface_dump::Snapshot finalColor;
    if (capturedDevice == device) {
        IDirect3DSurface9* surface = nullptr;
        if (SUCCEEDED(IDirect3DDevice9_GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &surface))) {
            D3DSURFACE_DESC desc{};
            if (SUCCEEDED(IDirect3DSurface9_GetDesc(surface, &desc))) finalColor = surface_dump::Queue(device, surface, desc);
            IDirect3DSurface9_Release(surface);
        }
    }
    capturedDevice = nullptr;
    Log("capture-begin id=%u boundary=%s", captureId, boundary);
    for (unsigned i = 0; i < eventCount; ++i) {
        const Event& event = events[i];
        Log("event index=%u kind=%s slot=%u resource=%p width=%u height=%u format=0x%08X usage=0x%08X multisample=%u",
            i, EventName(event.kind), event.slot, const_cast<void*>(event.resource), event.desc.Width, event.desc.Height,
            unsigned(event.desc.Format), unsigned(event.desc.Usage), unsigned(event.desc.MultiSampleType));
    }

    if (depthSample.resource) {
        Log("depth-sample match=%s shader=0x%016llX slot=%d resource=%p srgb=%d",
            depthSample.shader.hash == shader_bytecode::SikkmodShadowBlur ? "sikkmod-shadow-blur" : "ctab",
            static_cast<unsigned long long>(depthSample.shader.hash), depthSample.shader.depthSampler,
            const_cast<void*>(depthSample.resource), depthSample.srgb);
        if (depthSample.hasScreenRes) {
            Log("depth-constant name=screen-res slot=%d value=%.9g,%.9g,%.9g,%.9g", depthSample.shader.screenRes,
                depthSample.screenRes[0], depthSample.screenRes[1], depthSample.screenRes[2], depthSample.screenRes[3]);
        }
        if (depthSample.hasNearPlane) {
            Log("depth-constant name=near-plane slot=%d value=%.9g", depthSample.shader.nearPlane, depthSample.nearPlane[0]);
        }
        if (depthSample.hasFarPlane) {
            Log("depth-constant name=far-plane slot=%d value=%.9g", depthSample.shader.farPlane, depthSample.farPlane[0]);
        }
        if (depthSample.hasClipDepthScale) {
            Log("depth-constant name=clip-depth-scale slot=0 value=%.9g", depthSample.clipDepthScale[0]);
        }
    } else {
        Log("depth-sample match=none shaders_examined=%u", nextShader);
    }
    if (depthEncoder.shader) {
        Log("depth-constant name=clip-depth-inverse-scale slot=4 shader=0x%016llX value=%.9g",
            static_cast<unsigned long long>(depthEncoder.shader), depthEncoder.inverseScale);
    }
    if (geometryTransforms.recorded) {
        const auto& shader = geometryTransforms.shader;
        LogTransform("object-to-clip", shader.hash, shader.objectToClip, geometryTransforms.objectToClip);
        LogTransform("object-to-world", shader.hash, shader.objectToWorld, geometryTransforms.objectToWorld);
    }
    unsigned artifacts = 0;
    if (SaveSnapshot(depthSample.snapshot, live_server::Depth)) artifacts |= live_server::Depth.bit;
    if (SaveSnapshot(sceneCopy, live_server::SceneCopy)) artifacts |= live_server::SceneCopy.bit;
    if (SaveSnapshot(finalColor, live_server::Final)) artifacts |= live_server::Final.bit;
    Log("capture-end id=%u events=%u dropped=%u", captureId, eventCount, droppedEvents);

    depthSample = {};
    geometryTransforms = {};
    depthEncoder = {};
    captureBackBuffer = nullptr;
    backBufferWidth = backBufferHeight = 0;
    for (auto& entry : shaderCache) {
        if (entry.shader) IDirect3DPixelShader9_Release(entry.shader);
        entry = {};
    }
    nextShader = 0;
    live_server::PublishCapture(captureId, artifacts);
}

bool PollCaptureRequest()
{
    const ULONGLONG now = GetTickCount64();
    if (now < nextRequestCheck) return false;
    nextRequestCheck = now + 250;

    const DWORD attributes = GetFileAttributesW(captureRequestPath);
    const bool exists = attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
    if (exists && !requestSeen) Log("status stage=capture-request source=file");
    requestSeen = exists;
    return exists;
}

void FrameBoundary(IDirect3DDevice9* device, bool present)
{
    if (!TryAcquireSRWLockExclusive(&captureLock)) return;
    if (present && !presentObserved) {
        Log("status stage=present");
        presentObserved = true;
    }
    // Give the standard Present path priority. Some D3D9 clients present directly via their swap chain.
    if (!present && (presentObserved || ++endSceneCount < 30)) {
        ReleaseSRWLockExclusive(&captureLock);
        return;
    }
    if (!present && endSceneCount == 30) Log("status stage=endscene-fallback");
    live_server::lastFrame.store(GetTickCount(), std::memory_order_relaxed);

    const bool keyDown = (GetAsyncKeyState(VK_F8) & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    if (capturedDevice) {
        FinishCapture(device, capturedDevice == device ? (present ? "present" : "endscene") : "device-changed");
    }
    const bool keyPressed = keyDown && !keyWasDown;
    const bool fileRequested = PollCaptureRequest();
    if (live_server::captureState.load(std::memory_order_acquire) == live_server::CaptureState::Queued) {
        StartCapture(device, "live");
    } else if (keyPressed || fileRequested) {
        DWORD foregroundProcess = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
        if (foregroundProcess == GetCurrentProcessId()) {
            if (fileRequested && DeleteFileW(captureRequestPath)) {
                requestSeen = false;
                StartCapture(device, "file");
            } else if (keyPressed) {
                StartCapture(device, "hotkey");
            }
        } else if (keyPressed) {
            Log("status stage=hotkey-ignored reason=game-not-foreground");
        }
    }
    keyWasDown = keyDown;
    ReleaseSRWLockExclusive(&captureLock);
}

HRESULT WINAPI ObservePresent(IDirect3DDevice9* device, const RECT* source, const RECT* destination,
    HWND window, const RGNDATA* dirtyRegion)
{
    FrameBoundary(device, true);
    return original.Present(device, source, destination, window, dirtyRegion);
}

HRESULT WINAPI ObserveEndScene(IDirect3DDevice9* device)
{
    FrameBoundary(device, false);
    return original.EndScene(device);
}

template <typename Method>
bool InstallHook(Method& slot, Method expected, Method hook)
{
    DWORD protection;
    if (!VirtualProtect(&slot, sizeof(slot), PAGE_READWRITE, &protection)) return false;
    void* previous = InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&slot),
        reinterpret_cast<void*>(hook), reinterpret_cast<void*>(expected));
    DWORD ignored;
    VirtualProtect(&slot, sizeof(slot), protection, &ignored);
    return previous == reinterpret_cast<void*>(expected);
}

IDirect3DDevice9Vtbl* GetDeviceTable(HMODULE d3d9)
{
    auto createD3d = reinterpret_cast<IDirect3D9* (WINAPI*)(UINT)>(GetProcAddress(d3d9, "Direct3DCreate9"));
    if (!createD3d) return nullptr;
    IDirect3D9* d3d = createD3d(D3D_SDK_VERSION);
    if (!d3d) return nullptr;

    // DXVK shares the COM table between devices. A hidden device finds it even if FEAR has already created its device.
    HWND window = CreateWindowExW(0, L"STATIC", L"FEAR Render Diagnostics", WS_POPUP,
        0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) {
        IDirect3D9_Release(d3d);
        return nullptr;
    }
    D3DPRESENT_PARAMETERS params{};
    params.BackBufferWidth = 64;
    params.BackBufferHeight = 64;
    params.SwapEffect = D3DSWAPEFFECT_DISCARD;
    params.Windowed = TRUE;
    params.hDeviceWindow = window;
    params.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    HRESULT result = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
        D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &params, &device);
    IDirect3DDevice9Vtbl* table = nullptr;
    if (SUCCEEDED(result) && device) {
        table = device->lpVtbl;
        IDirect3DDevice9_Release(device);
    }
    DestroyWindow(window);
    IDirect3D9_Release(d3d);
    if (!table) Log("error stage=create-probe hresult=0x%08X", unsigned(result));
    return table;
}

DWORD WINAPI Initialize(void* self)
{
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return 0;
    const wchar_t* separator = std::wcsrchr(path, L'\\');
    if (!separator || _wcsicmp(separator + 1, L"FEAR.exe") != 0) return 0;

    pluginModule = static_cast<HMODULE>(self);
    if (!SiblingPath(pluginModule, CaptureRequestName, captureRequestPath) || !SiblingPath(pluginModule, LogName, path)) return 0;
    logFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logFile == INVALID_HANDLE_VALUE) return 0;
    Log("status stage=loaded schema=2 hotkey=Ctrl+Shift+F8 request_file=FEAR.RenderDiagnostics.request");

    if (!SiblingPath(nullptr, L"d3d9.dll", path)) return 0;
    HMODULE d3d9 = nullptr;
    for (unsigned retry = 0; retry < 200 && !d3d9; ++retry) {
        if (!GetModuleHandleExW(0, path, &d3d9)) Sleep(50);
    }
    if (!d3d9) {
        Log("error stage=find-d3d9 expected=game-local-d3d9.dll");
        return 0;
    }

    IDirect3DDevice9Vtbl* table = GetDeviceTable(d3d9);
    if (!table) {
        FreeLibrary(d3d9);
        return 0;
    }
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&Initialize), &pinned)) {
        Log("error stage=pin-plugin");
        FreeLibrary(d3d9);
        return 0;
    }

    AcquireSRWLockExclusive(&captureLock);
    original = *table;
    const bool rt = InstallHook(table->SetRenderTarget, original.SetRenderTarget, ObserveRenderTarget);
    const bool depth = InstallHook(table->SetDepthStencilSurface, original.SetDepthStencilSurface, ObserveDepthStencil);
    const bool texture = InstallHook(table->SetTexture, original.SetTexture, ObserveTexture);
    const bool copy = InstallHook(table->StretchRect, original.StretchRect, ObserveCopy);
    const bool draw = InstallHook(table->DrawPrimitive, original.DrawPrimitive, ObserveDrawPrimitive);
    const bool indexed = InstallHook(table->DrawIndexedPrimitive, original.DrawIndexedPrimitive, ObserveDrawIndexedPrimitive);
    const bool up = InstallHook(table->DrawPrimitiveUP, original.DrawPrimitiveUP, ObserveDrawPrimitiveUP);
    const bool indexedUp = InstallHook(table->DrawIndexedPrimitiveUP, original.DrawIndexedPrimitiveUP, ObserveDrawIndexedPrimitiveUP);
    const bool end = InstallHook(table->EndScene, original.EndScene, ObserveEndScene);
    const bool present = InstallHook(table->Present, original.Present, ObservePresent);
    Log("status stage=hooks render_target=%d depth=%d texture=%d copy=%d present=%d endscene=%d",
        rt, depth, texture, copy, present, end);
    Log("status stage=draw-hooks draw=%d indexed=%d up=%d indexed_up=%d", draw, indexed, up, indexedUp);
    ReleaseSRWLockExclusive(&captureLock);

    if (SiblingPath(pluginModule, L"FEAR.RenderDiagnostics.ini", path)) {
        const unsigned port = GetPrivateProfileIntW(L"Live", L"Port", 0, path);
        if (port > 0 && port <= 65535) {
            const bool listening = live_server::Start(pluginModule, port);
            Log("%s stage=live-server port=%u listening=%d", listening ? "status" : "error", port, listening);
        }
    }
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void*)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        HANDLE worker = CreateThread(nullptr, 0, Initialize, instance, 0, nullptr);
        if (!worker) return FALSE;
        CloseHandle(worker);
    }
    return TRUE;
}
