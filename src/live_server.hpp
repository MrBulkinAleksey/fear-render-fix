#pragma once

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <cstdio>
#include <cwchar>
#include <initializer_list>
#include <string_view>

#include "light_scan.hpp"

namespace live_server {

enum class CaptureState { Idle, Queued, QueuedReplay, Capturing };

struct Artifact {
    std::string_view name;
    const wchar_t* fileSuffix;
    unsigned bit;
};

constexpr Artifact Depth{"depth", L"depth", 1};
constexpr Artifact SceneCopy{"scene-copy", L"scene-copy", 2};
constexpr Artifact Final{"final", L"final", 4};
constexpr Artifact Upscaled{"upscaled", L"upscaled", 8};
constexpr DWORD MaxLogBytes = 1024 * 1024;
constexpr DWORD MaxSnapshotBytes = 4096u * 4096 * 4 + 54;
constexpr unsigned MaxReadBytes = 256;

inline std::atomic<CaptureState> captureState = CaptureState::Idle;
inline std::atomic<std::uint64_t> latestCapture = 0;
inline std::atomic<DWORD> lastFrame = 0;
// FSR on every frame: a request from the bridge (-1 none, 0 off, 1 on) and the state (0 off, 1 on, 2 failed)
inline std::atomic<int> fsrRequest = -1;
inline std::atomic<int> fsrState = 0;
inline std::atomic<int> contactShadowRequest = -1;
// flashlight-shadows on|off: screen-space shadows of the flashlight's light ([ContactShadows] Flashlight)
inline std::atomic<int> flashlightShadowRequest = -1;
// Enabled in bit 0, affected draws in bits 1–32, then distinct lights in the last frame.
inline std::atomic<std::uint64_t> contactShadowStatus = 0;
inline std::atomic<int> indirectLightRequest = -1;
inline std::atomic<int> reflectionFilterRequest = -1;
inline std::atomic<int> screenReflectionsRequest = -1;
inline std::atomic<int> occlusionRequest = -1;
inline std::atomic<int> temporalNoiseRequest = -1;
inline std::atomic<int> objectMotionRequest = -1;
inline std::atomic<int> detailRequest = -1;
inline std::atomic<bool> detailPickRequest = false;
inline std::atomic<bool> skyProbeRequest = false;
inline std::atomic<int> bicubicRequest = -1;
inline std::atomic<int> specularAntialiasRequest = -1; // thousandths
// detail-tune: colour low, high, bumps low, high, floor, albedo, bumps, tiling; read by the render thread once ready
inline std::array<float, 8> detailTune{};
inline std::atomic<bool> detailTuneReady = false;
// detail-gloss: gloss low, high, shine low, high
inline std::array<float, 4> detailGloss{};
inline std::atomic<bool> detailGlossReady = false;
// Strengths in thousandths, -1 for no request
inline std::atomic<int> indirectStrengthRequest = -1;
inline std::atomic<int> rtBounceStrengthRequest = -1; // rt-bounce-strength 0-16, in thousandths
inline std::atomic<int> bounceOverAmbientRequest = -1; // bounce-over-ambient 0-1, in thousandths
inline std::atomic<int> bounceEmissiveRequest = -1;    // rt-bounce-emissive 0-64, in thousandths
inline std::atomic<int> ambientScaleRequest = -1;      // rt-ambient-scale 0-64, in thousandths
inline std::atomic<int> occlusionStrengthRequest = -1;
inline std::atomic<int> occlusionRadiusRequest = -1;
inline std::atomic<int> occlusionThinRequest = -1;
inline std::atomic<int> effectsRequest = -1;       // 0 off, 1 on, 2 reload (and on)
inline std::atomic<unsigned> effectsStatus = 0;     // before-FSR state, after-FSR state (2 bits each), passes above
// effects-set: a setting's name and value (empty: the effect's default), taken by the render thread once ready
inline SRWLOCK effectsValueLock = SRWLOCK_INIT;
inline std::string effectsValueName, effectsValueText;
inline std::atomic<bool> effectsValueReady = false;
// effects-list: which list (0 before FSR, 1 after) and its comma separated effects, under effectsValueLock
inline int effectsListStage = 0;
inline std::string effectsListText;
inline std::atomic<bool> effectsListReady = false;
inline std::atomic<int> indirectRaysRequest = -1;  // 1 rays marched through the depth, 0 the taps around the pixel
// rt-view: the ray-traced debug view to show (0-5, see [RayTracing] DebugView); rtViewStatus is the one shown, or -1
// with ray tracing off
inline std::atomic<int> rtViewRequest = -1;
// rt-skip N (0-511): parts of the trace left out for a cost measurement (rt_trace.hlsl Skip*), 0 none
inline std::atomic<int> rtSkipRequest = -1;
inline std::atomic<int> rtViewStatus = -1;
// rt-ao on|off: the traced occlusion in place of the screen-space one; rtAoStatus 1 on, 0 off, -1 ray tracing off
inline std::atomic<int> rtAoRequest = -1;
inline std::atomic<int> rtAoStatus = -1;
// rt-bounce on|off: the traced bounce in place of the screen-space one, as rt-ao
inline std::atomic<int> rtBounceRequest = -1;
inline std::atomic<int> rtBounceStatus = -1;
inline std::atomic<int> rtReflectionsRequest = -1, rtReflectionsStatus = -1;
inline std::atomic<int> rtLampShadowsRequest = -1, rtLampShadowsStatus = -1;
inline std::atomic<int> rtLampLightRequest = -1, rtLampLightStatus = -1;
inline std::atomic<int> rtFastReflectionsRequest = -1, rtFastReflectionsStatus = -1;
// gbuffer-probe X Y [X Y ...]: the G-buffer (normal, albedo, specular with gloss) at up to eight render pixels, read
// back at the next frame's end and logged as stage=gbuffer-probe lines; (x + 1) << 32 | (y + 1) a point, 0 none
inline std::array<std::atomic<std::uint64_t>, 8> gbufferProbePoints{};
inline std::atomic<bool> gbufferProbeRequest = false;
// rt-characters on|off: characters and bodies in the traced scene (each pose skinned and rebuilt)
inline std::atomic<int> rtCharactersRequest = -1, rtCharactersStatus = -1;
inline std::atomic<int> rtSmokeRequest = -1, rtSmokeStatus = -1;
inline std::atomic<unsigned> rtSmokeParticles = 0;
// The level lamps the registry keeps (rt-lights in the log), and rt-light-scan's state (light_scan.hpp)
inline std::atomic<unsigned> rtLightsKept = 0;
// indirect-ray: length, thickness, feedback; read by the render thread once ready
inline std::array<float, 3> indirectRayTune{};
inline std::atomic<bool> indirectRayTuneReady = false;
inline std::atomic<int> skinScatterRequest = -1;  // strength 0-1 in thousandths
inline std::atomic<int> skinWidthRequest = -1;    // width 0.2-8 game units in thousandths
inline std::atomic<int> skinMaskRequest = -1;     // 1 shows the skin mask, 0 the scene
inline std::atomic<unsigned> lightingStatus = 0;

// Coverage and opacity use thousandths. A negative field leaves that setting as it is.
struct CloudSettings {
    int enabled = -1;
    int coverage = -1;
    int opacity = -1;
};

inline SRWLOCK cloudSettingsLock = SRWLOCK_INIT;
inline CloudSettings pendingCloudSettings;
inline CloudSettings appliedCloudSettings{0, 400, 1000};

inline CloudSettings TakeCloudSettings()
{
    AcquireSRWLockExclusive(&cloudSettingsLock);
    const auto settings = pendingCloudSettings;
    pendingCloudSettings = {};
    ReleaseSRWLockExclusive(&cloudSettingsLock);
    return settings;
}

inline void PublishCloudSettings(const CloudSettings& settings)
{
    AcquireSRWLockExclusive(&cloudSettingsLock);
    appliedCloudSettings = settings;
    ReleaseSRWLockExclusive(&cloudSettingsLock);
}

using LightPosition = std::array<int, 3>;
constexpr std::uint64_t AllContactLights = 1;
constexpr int LightCoordinateLimit = 1 << 20;

constexpr std::uint64_t PackLightPosition(const LightPosition& position)
{
    std::uint64_t packed = std::uint64_t{1} << 63;
    for (std::size_t i = 0; i < position.size(); ++i)
        packed |= std::uint64_t(position[i] + LightCoordinateLimit) << (i * 21);
    return packed;
}

constexpr LightPosition UnpackLightPosition(std::uint64_t packed)
{
    LightPosition position{};
    for (std::size_t i = 0; i < position.size(); ++i)
        position[i] = int((packed >> (i * 21)) & 0x1fffff) - LightCoordinateLimit;
    return position;
}

inline std::atomic<std::uint64_t> contactLightRequest = 0;
inline std::atomic<std::uint64_t> contactLightPosition = AllContactLights;
// Live Neural Rendering & universal DXR toggles
inline std::atomic<int> nrRequest = -1;
inline std::atomic<int> nrPassesRequest = -1;
inline std::atomic<int> nrStyleRequest = -1;
inline std::atomic<int> nrIntensityMilli = -1;
inline std::atomic<int> nrInterleaveRequest = -1;
inline std::atomic<int> nrHaloMilli = -1;
inline std::atomic<int> fgRequest = -1;
inline std::atomic<int> dxrNrdEnabled = 1;
inline std::atomic<int> dxrReservoirsEnabled = 1;
inline std::atomic<int> dxrProbesEnabled = 0;
inline std::atomic<int> dxrFullRoughnessMilli = 500;
inline std::atomic<int> dxrAmbientMilli = 40;
inline std::atomic<int> dxrLightScaleMilli = 1200;
inline constexpr int DefaultDxrEmissiveScaleMilli = 12000;
inline std::atomic<int> dxrEmissiveScaleMilli = DefaultDxrEmissiveScaleMilli;
inline HMODULE pluginModule = nullptr;
inline const unsigned char* imageBase = nullptr;
inline unsigned imageSize = 0;
inline wchar_t renderLog[MAX_PATH]{};
inline wchar_t dxvkLog[MAX_PATH]{};
inline wchar_t helperLog[MAX_PATH]{};

inline bool SiblingPath(HMODULE module, const wchar_t* name, wchar_t (&path)[MAX_PATH])
{
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    wchar_t* separator = std::wcsrchr(path, L'\\');
    if (!separator || size_t(separator - path + 1) + std::wcslen(name) >= MAX_PATH) return false;
    std::wcscpy(separator + 1, name);
    return true;
}

inline bool SnapshotPath(HMODULE module, unsigned id, const Artifact& artifact, wchar_t (&path)[MAX_PATH])
{
    wchar_t fileName[96];
    const int length = std::swprintf(fileName, 96, L"FEAR.RenderFix.capture-%u-%u-%ls.bmp",
        unsigned(GetCurrentProcessId()), id, artifact.fileSuffix);
    return length > 0 && length < 96 && SiblingPath(module, fileName, path);
}

inline void PublishCapture(unsigned id, unsigned artifacts)
{
    latestCapture.store((std::uint64_t(id) << 32) | artifacts, std::memory_order_release);
    captureState.store(CaptureState::Idle, std::memory_order_release);
}

inline bool Send(SOCKET client, const void* bytes, DWORD size)
{
    const auto* buffer = static_cast<const char*>(bytes);
    while (size > 0) {
        const int sent = send(client, buffer, static_cast<int>(size), 0);
        if (sent <= 0) return false;
        size -= static_cast<DWORD>(sent);
        buffer += sent;
    }
    return true;
}

inline void Error(SOCKET client, std::string_view message)
{
    if (Send(client, "ERR ", 4) && Send(client, message.data(), static_cast<DWORD>(message.size()))) {
        Send(client, "\n", 1);
    }
}

inline bool SendHeader(SOCKET client, DWORD bytes)
{
    char header[32];
    const int length = std::snprintf(header, sizeof(header), "OK %lu\n", static_cast<unsigned long>(bytes));
    return length > 0 && length < int(sizeof(header)) && Send(client, header, static_cast<DWORD>(length));
}

inline void SendFile(SOCKET client, const wchar_t* path, DWORD limit, bool tail)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        Error(client, "file unavailable");
        return;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || (!tail && size.QuadPart > limit)) {
        Error(client, "unexpected file size");
        CloseHandle(file);
        return;
    }

    LARGE_INTEGER offset{};
    if (size.QuadPart > limit) offset.QuadPart = size.QuadPart - limit;
    DWORD remaining = static_cast<DWORD>(size.QuadPart - offset.QuadPart);
    if (!SetFilePointerEx(file, offset, nullptr, FILE_BEGIN)) {
        Error(client, "could not seek in file");
    } else if (SendHeader(client, remaining)) {
        char buffer[32 * 1024];
        while (remaining) {
            DWORD read = 0;
            const DWORD count = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
            if (!ReadFile(file, buffer, count, &read, nullptr) || !read || !Send(client, buffer, read)) break;
            remaining -= read;
        }
    }
    CloseHandle(file);
}

inline bool ParseUnsigned(std::string_view value, unsigned& result, int radix = 10)
{
    if (value.empty()) return false;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result, radix);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

inline void ReadMemory(SOCKET client, std::string_view arguments)
{
    const auto split = arguments.find(' ');
    unsigned rva = 0;
    unsigned size = 0;
    if (split == std::string_view::npos || !ParseUnsigned(arguments.substr(0, split), rva, 16) ||
        !ParseUnsigned(arguments.substr(split + 1), size) || !size || size > MaxReadBytes ||
        rva >= imageSize || size > imageSize - rva) {
        Error(client, "expected a readable FEAR.exe RVA and 1-256 bytes");
        return;
    }

    unsigned char bytes[MaxReadBytes];
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), imageBase + rva, bytes, size, &read) || read != size) {
        Error(client, "memory range unreadable");
    } else if (SendHeader(client, size)) {
        Send(client, bytes, size);
    }
}

inline void ReadSnapshot(SOCKET client, std::string_view arguments)
{
    const auto split = arguments.find(' ');
    unsigned id = 0;
    const auto capture = latestCapture.load(std::memory_order_acquire);
    if (split == std::string_view::npos || !ParseUnsigned(arguments.substr(0, split), id) ||
        !id || id != (capture >> 32)) {
        Error(client, "snapshot is unavailable for that capture");
        return;
    }

    const auto role = arguments.substr(split + 1);
    for (const auto& artifact : {Depth, SceneCopy, Final, Upscaled}) {
        wchar_t path[MAX_PATH];
        if (role == artifact.name && (capture & artifact.bit) && SnapshotPath(pluginModule, id, artifact, path)) {
            SendFile(client, path, MaxSnapshotBytes, false);
            return;
        }
    }
    Error(client, "snapshot unavailable");
}

inline void SendStatus(SOCKET client, bool accepted, bool includeClouds = false)
{
    const auto state = captureState.load(std::memory_order_acquire);
    const auto capture = latestCapture.load(std::memory_order_acquire);
    const auto tick = lastFrame.load(std::memory_order_relaxed);
    const char* phase = state == CaptureState::Capturing ? "capturing" : state == CaptureState::Idle ? "idle" : "queued";
    const int fsr = fsrState.load(std::memory_order_relaxed);
    const auto contactShadows = contactShadowStatus.load(std::memory_order_relaxed);
    const auto lighting = lightingStatus.load(std::memory_order_relaxed);
    const auto target = contactLightPosition.load(std::memory_order_relaxed);
    char light[48] = "null";
    if (target != AllContactLights) {
        const auto position = UnpackLightPosition(target);
        std::snprintf(light, sizeof(light), "[%d,%d,%d]", position[0], position[1], position[2]);
    }
    char cloudFields[96]{};
    if (includeClouds) {
        AcquireSRWLockShared(&cloudSettingsLock);
        const auto clouds = appliedCloudSettings;
        ReleaseSRWLockShared(&cloudSettingsLock);
        std::snprintf(cloudFields, sizeof(cloudFields),
            ",\"volumetric_clouds\":{\"enabled\":%s,\"coverage\":%d.%03d,\"opacity\":%d.%03d}",
            clouds.enabled ? "true" : "false", clouds.coverage / 1000, clouds.coverage % 1000,
            clouds.opacity / 1000, clouds.opacity % 1000);
    }
    const unsigned effects = effectsStatus.load(std::memory_order_relaxed);
    static const char* const effectStates[4] = {"off", "loading", "on", "failed"};
    char effectFields[96]{};
    std::snprintf(effectFields, sizeof(effectFields), ",\"effects\":\"%s\",\"effects_after_upscale\":\"%s\",\"effect_passes\":%u",
        effectStates[effects & 3], effectStates[(effects >> 2) & 3], effects >> 4);
    static const char* const scanStates[4] = {"never", "running", "done", "failed"};
    char json[1400];
    const int bytes = std::snprintf(json, sizeof(json),
        "{\"process_id\":%u,\"capture_state\":\"%s\",\"capture_id\":%u,\"snapshots\":%u,"
        "\"accepted\":%s,\"last_frame_ms\":%lld,\"image_base\":\"0x%08X\",\"image_size\":%u,\"fsr\":\"%s\","
        "\"contact_shadows\":%s,\"contact_shadow_draws\":%u,\"contact_shadow_lights\":%u,\"contact_shadow_light\":%s,"
        "\"indirect_light\":%s,\"reflection_filter\":%s,\"ambient_occlusion\":%s,\"temporal_noise\":%s,"
        "\"object_motion\":%s,\"detail_textures\":%s,\"screen_reflections\":%s,\"indirect_rays\":%s,\"rt_view\":%d,"
        "\"rt_ao\":%d,\"rt_bounce\":%d,\"rt_reflections\":%d,\"rt_lamp_shadows\":%d,\"rt_lamp_light\":%d,\"rt_characters\":%d,"
        "\"rt_smoke\":%d,\"rt_smoke_particles\":%u,\"rt_lights_kept\":%u,\"rt_light_scan\":\"%s\"%s%s}",
        unsigned(GetCurrentProcessId()), phase, unsigned(capture >> 32), unsigned(capture), accepted ? "true" : "false",
        tick ? static_cast<long long>(GetTickCount() - tick) : -1ll,
        static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(imageBase)), imageSize,
        fsr == 2 ? "failed" : fsr == 1 ? "on" : "off", contactShadows & 1 ? "true" : "false",
        unsigned(contactShadows >> 1), unsigned(contactShadows >> 33), light,
        lighting & 1 ? "true" : "false", lighting & 2 ? "true" : "false", lighting & 4 ? "true" : "false",
        lighting & 8 ? "true" : "false", lighting & 16 ? "true" : "false", lighting & 32 ? "true" : "false",
        lighting & 64 ? "true" : "false", lighting & 128 ? "true" : "false", rtViewStatus.load(std::memory_order_relaxed),
        rtAoStatus.load(std::memory_order_relaxed), rtBounceStatus.load(std::memory_order_relaxed),
        rtReflectionsStatus.load(std::memory_order_relaxed), rtLampShadowsStatus.load(std::memory_order_relaxed),
        rtLampLightStatus.load(std::memory_order_relaxed), rtCharactersStatus.load(std::memory_order_relaxed),
        rtSmokeStatus.load(std::memory_order_relaxed), rtSmokeParticles.load(std::memory_order_relaxed),
        rtLightsKept.load(std::memory_order_relaxed),
        scanStates[std::clamp(light_scan::state.load(std::memory_order_relaxed), 0, 3)], effectFields, cloudFields);
    if (bytes > 0 && bytes < int(sizeof(json)) && SendHeader(client, static_cast<DWORD>(bytes))) {
        Send(client, json, static_cast<DWORD>(bytes));
    }
}

inline void SelectContactLight(SOCKET client, std::string_view args)
{
    if (args == "all") {
        contactLightRequest.store(AllContactLights, std::memory_order_relaxed);
        SendStatus(client, true);
        return;
    }
    LightPosition position{};
    for (std::size_t i = 0; i < position.size(); ++i) {
        const auto sep = args.find(' ');
        const auto value = args.substr(0, sep);
        if (value.empty() || (sep == std::string_view::npos) != (i + 1 == position.size())) {
            Error(client, "expected three integer light coordinates");
            return;
        }
        const auto result = std::from_chars(value.data(), value.data() + value.size(), position[i]);
        if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
            position[i] < -LightCoordinateLimit || position[i] >= LightCoordinateLimit) {
            Error(client, "invalid light coordinate");
            return;
        }
        if (sep != std::string_view::npos) args.remove_prefix(sep + 1);
    }
    contactLightRequest.store(PackLightPosition(position), std::memory_order_relaxed);
    SendStatus(client, true);
}

inline void SetCloudSettings(SOCKET client, std::string_view args)
{
    CloudSettings settings;
    const auto read = [&](int& field, int max, bool last) {
        const auto separator = args.find(' ');
        if ((separator == std::string_view::npos) != last) return false;
        const auto token = args.substr(0, separator);
        if (token.empty()) return false;
        if (!last) args.remove_prefix(separator + 1);
        if (token == "-") return true;
        const auto result = std::from_chars(token.data(), token.data() + token.size(), field);
        return result.ec == std::errc{} && result.ptr == token.data() + token.size() && field >= 0 && field <= max;
    };
    if (!read(settings.enabled, 1, false) || !read(settings.coverage, 1000, false) || !read(settings.opacity, 1000, true) ||
        (settings.enabled < 0 && settings.coverage < 0 && settings.opacity < 0)) {
        Error(client, "expected enabled (0-1), coverage and opacity (0-1000); use - to leave a setting unchanged");
        return;
    }
    AcquireSRWLockExclusive(&cloudSettingsLock);
    if (settings.enabled >= 0) pendingCloudSettings.enabled = settings.enabled;
    if (settings.coverage >= 0) pendingCloudSettings.coverage = settings.coverage;
    if (settings.opacity >= 0) pendingCloudSettings.opacity = settings.opacity;
    ReleaseSRWLockExclusive(&cloudSettingsLock);
    SendStatus(client, true, true);
}

inline void Serve(SOCKET client)
{
    DWORD timeout = 2500;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    char buffer[1024];  // long enough for an effects-list of several file names
    for (size_t i = 0; i < sizeof(buffer); ++i) {
        if (recv(client, buffer + i, 1, 0) != 1) return;
        if (buffer[i] != '\n') continue;
        const std::string_view command(buffer, i);
        if (command == "status" || command == "status extended") {
            SendStatus(client, false, command == "status extended");
        } else if (command == "capture" || command == "fsr-replay") {
            auto expected = CaptureState::Idle;
            const auto requested = command == "capture" ? CaptureState::Queued : CaptureState::QueuedReplay;
            SendStatus(client, captureState.compare_exchange_strong(expected, requested));
        } else if (command == "fsr on" || command == "fsr off") {
            fsrRequest.store(command == "fsr on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "contact-shadows on" || command == "contact-shadows off") {
            contactShadowRequest.store(command == "contact-shadows on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "flashlight-shadows on" || command == "flashlight-shadows off") {
            flashlightShadowRequest.store(command == "flashlight-shadows on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("contact-light ")) {
            SelectContactLight(client, command.substr(14));
        } else if (command == "indirect-light on" || command == "indirect-light off") {
            indirectLightRequest.store(command == "indirect-light on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "reflection-filter on" || command == "reflection-filter off") {
            reflectionFilterRequest.store(command == "reflection-filter on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "screen-reflections on" || command == "screen-reflections off") {
            screenReflectionsRequest.store(command == "screen-reflections on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("volumetric-clouds ")) {
            SetCloudSettings(client, command.substr(sizeof("volumetric-clouds ") - 1));
        } else if (command == "ambient-occlusion on" || command == "ambient-occlusion off") {
            occlusionRequest.store(command == "ambient-occlusion on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "temporal-noise on" || command == "temporal-noise off") {
            temporalNoiseRequest.store(command == "temporal-noise on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "detail-textures on" || command == "detail-textures off") {
            detailRequest.store(command == "detail-textures on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "detail-pick") {
            detailPickRequest.store(true, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "sky-probe") {
            skyProbeRequest.store(true, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "bicubic on" || command == "bicubic off") {
            bicubicRequest.store(command == "bicubic on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("specular-aa ")) {
            const std::string text(command.substr(12));
            char* end = nullptr;
            const double value = std::strtod(text.c_str(), &end);
            if (text.empty() || *end || !(value >= 0) || value > 8) {
                Error(client, "expected a specular AA strength from 0 to 8");
            } else {
                specularAntialiasRequest.store(int(value * 1000 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("detail-gloss ")) {
            std::array<float, 4> values{};
            const std::string text(command.substr(13));
            const char* cursor = text.c_str();
            bool ok = true;
            for (auto& value : values) {
                char* end = nullptr;
                const double parsed = std::strtod(cursor, &end);
                if (end == cursor || !(parsed >= 0) || parsed > 1) {
                    ok = false;
                    break;
                }
                value = float(parsed);
                cursor = end;
            }
            if (!ok || *cursor || detailGlossReady.load(std::memory_order_acquire)) {
                Error(client, "expected 4 numbers from 0 to 1: gloss low high, shine low high");
            } else {
                detailGloss = values;
                detailGlossReady.store(true, std::memory_order_release);
                SendStatus(client, true);
            }
        } else if (command.starts_with("detail-tune ")) {
            std::array<float, 8> values{};
            const std::string text(command.substr(12));
            const char* cursor = text.c_str();
            bool ok = true;
            for (auto& value : values) {
                char* end = nullptr;
                const double parsed = std::strtod(cursor, &end);
                if (end == cursor || !(parsed >= 0) || parsed > 64) {
                    ok = false;
                    break;
                }
                value = float(parsed);
                cursor = end;
            }
            if (!ok || *cursor) {
                Error(client, "expected 8 numbers: colour low high, bumps low high, share on detailed maps, albedo, bumps, tiling");
            } else if (!detailTuneReady.load(std::memory_order_acquire)) {
                detailTune = values;
                detailTuneReady.store(true, std::memory_order_release);
                SendStatus(client, true);
            } else {
                Error(client, "a tune is still waiting for the next frame");
            }
        } else if (command == "object-motion on" || command == "object-motion off") {
            objectMotionRequest.store(command == "object-motion on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("occlusion-radius ") || command.starts_with("occlusion-thin ")) {
            // Radius in game units (10-400), thin occluder compensation (0-4)
            const bool radius = command[10] == 'r';
            const auto text = std::string(command.substr(radius ? 17 : 15));
            char* end = nullptr;
            const double value = std::strtod(text.c_str(), &end);
            if (text.empty() || *end || !(value >= (radius ? 10.0 : 0.0)) || value > (radius ? 400.0 : 4.0)) {
                Error(client, "expected a value in range");
            } else {
                (radius ? occlusionRadiusRequest : occlusionThinRequest).store(int(value * 1000 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command == "effects on" || command == "effects off" || command == "effects reload") {
            effectsRequest.store(command == "effects off" ? 0 : command == "effects on" ? 1 : 2, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("effects-list before ") || command.starts_with("effects-list after ")) {
            // The list's effects, comma separated (nothing: an empty list)
            const bool after = command.starts_with("effects-list after ");
            std::string list(command.substr(after ? 19 : 20));
            if (list.size() > 1024 || list.find_first_of("\\/:") != std::string::npos) {
                Error(client, "expected .fx file names in the shader folder, comma separated");
            } else if (effectsListReady.load(std::memory_order_acquire)) {
                Error(client, "a list is still waiting for the next frame");
            } else {
                AcquireSRWLockExclusive(&effectsValueLock);
                effectsListStage = after ? 1 : 0;
                effectsListText = list;
                ReleaseSRWLockExclusive(&effectsValueLock);
                effectsListReady.store(true, std::memory_order_release);
                SendStatus(client, true);
            }
        } else if (command.starts_with("effects-set ")) {
            // A setting's name, then its value (the rest of the line; nothing for the effect's default)
            const std::string text(command.substr(12));
            const size_t space = text.find(' ');
            const std::string name = text.substr(0, space);
            std::string value = space == std::string::npos ? std::string() : text.substr(space + 1);
            while (!value.empty() && value.front() == ' ') value.erase(value.begin());
            const bool valid = !name.empty() && name.size() < 128 && value.size() < 256 &&
                std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
            if (!valid) {
                Error(client, "expected a setting name (letters, digits, _) and a value");
            } else if (effectsValueReady.load(std::memory_order_acquire)) {
                Error(client, "a setting is still waiting for the next frame");
            } else {
                AcquireSRWLockExclusive(&effectsValueLock);
                effectsValueName = name;
                effectsValueText = value;
                ReleaseSRWLockExclusive(&effectsValueLock);
                effectsValueReady.store(true, std::memory_order_release);
                SendStatus(client, true);
            }
        } else if (command == "rt-bounce on" || command == "rt-bounce off") {
            rtBounceRequest.store(command == "rt-bounce on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "rt-ao on" || command == "rt-ao off") {
            rtAoRequest.store(command == "rt-ao on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "rt-reflections on" || command == "rt-reflections off") {
            rtReflectionsRequest.store(command.ends_with(" on"), std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "rt-lamp-shadows on" || command == "rt-lamp-shadows off") {
            rtLampShadowsRequest.store(command.ends_with(" on"), std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "rt-light-scan") {
            // The memory search for the engine's lamp list, with the registry's kept lamps; results in the log
            light_scan::requested.store(true, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "rt-lamp-light on" || command == "rt-lamp-light off") {
            rtLampLightRequest.store(command.ends_with(" on"), std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "rt-fast-reflections on" || command == "rt-fast-reflections off") {
            rtFastReflectionsRequest.store(command.ends_with(" on"), std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("gbuffer-probe ")) {
            std::string_view rest = command.substr(sizeof("gbuffer-probe ") - 1);
            std::array<unsigned, 16> values{};
            std::size_t count = 0;
            bool valid = true;
            while (!rest.empty() && valid) {
                const auto space = rest.find(' ');
                const auto word = rest.substr(0, space);
                if (!word.empty()) {
                    valid = count < values.size() && ParseUnsigned(word, values[count]) && values[count] < 16384;
                    ++count;
                }
                rest = space == std::string_view::npos ? std::string_view{} : rest.substr(space + 1);
            }
            if (!valid || count == 0 || count % 2) {
                Error(client, "expected gbuffer-probe X Y [X Y ...], up to eight render pixels");
            } else {
                for (std::size_t i = 0; i < gbufferProbePoints.size(); ++i)
                    gbufferProbePoints[i].store(2 * i + 1 < count ? (std::uint64_t(values[2 * i] + 1) << 32) | (values[2 * i + 1] + 1) : 0,
                        std::memory_order_relaxed);
                gbufferProbeRequest.store(true, std::memory_order_release);
                SendStatus(client, true);
            }
        } else if (command == "rt-smoke on" || command == "rt-smoke off") {
            rtSmokeRequest.store(command.ends_with(" on"), std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "rt-characters on" || command == "rt-characters off") {
            rtCharactersRequest.store(command.ends_with(" on"), std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.size() == 9 && command.starts_with("rt-view ") && command[8] >= '0' && command[8] <= '5') {
            rtViewRequest.store(command[8] - '0', std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("rt-skip ") && command.size() > 8 && command.size() <= 11 &&
            command.find_first_not_of("0123456789", 8) == std::string_view::npos && std::stoi(std::string(command.substr(8))) <= 511) {
            rtSkipRequest.store(std::stoi(std::string(command.substr(8))), std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "indirect-rays on" || command == "indirect-rays off") {
            indirectRaysRequest.store(command == "indirect-rays on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("indirect-ray ")) {
            // Ray length 20-1000 and thickness 1-100 in game units, feedback 0-1
            float values[3]{};
            const std::string text(command.substr(13));
            int used = 0;
            const bool parsed = std::sscanf(text.c_str(), "%f %f %f %n", &values[0], &values[1], &values[2], &used) == 3 &&
                used == int(text.size());
            if (!parsed || !(values[0] >= 20 && values[0] <= 1000) || !(values[1] >= 1 && values[1] <= 100) ||
                !(values[2] >= 0 && values[2] <= 1)) {
                Error(client, "expected length 20-1000, thickness 1-100, feedback 0-1");
            } else if (!indirectRayTuneReady.load(std::memory_order_acquire)) {
                indirectRayTune = {values[0], values[1], values[2]};
                indirectRayTuneReady.store(true, std::memory_order_release);
                SendStatus(client, true);
            } else {
                Error(client, "a ray setting is still waiting for the next frame");
            }
        } else if (command.starts_with("rt-bounce-emissive ")) {
            // The traced bounce's light from glowing surfaces, times this ([RayTracing] BounceEmissive)
            const auto text = std::string(command.substr(19));
            char* end = nullptr;
            const double value = std::strtod(text.c_str(), &end);
            if (text.empty() || *end || !(value >= 0) || value > 64.0) {
                Error(client, "expected a factor from 0 to 64");
            } else {
                bounceEmissiveRequest.store(int(value * 1000 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("rt-ambient-scale ")) {
            // The rebuilt ambient at traced hits, times this ([RayTracing] AmbientScale)
            const auto text = std::string(command.substr(17));
            char* end = nullptr;
            const double value = std::strtod(text.c_str(), &end);
            if (text.empty() || *end || !(value >= 0) || value > 64.0) {
                Error(client, "expected a factor from 0 to 64");
            } else {
                ambientScaleRequest.store(int(value * 1000 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("bounce-over-ambient ")) {
            // The share of the game's ambient light the traced bounce must pass before it adds ([RayTracing] BounceOverAmbient)
            const auto text = std::string(command.substr(20));
            char* end = nullptr;
            const double value = std::strtod(text.c_str(), &end);
            if (text.empty() || *end || !(value >= 0) || value > 1.0) {
                Error(client, "expected a share from 0 to 1");
            } else {
                bounceOverAmbientRequest.store(int(value * 1000 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("rt-bounce-strength ")) {
            // The DXR bounce's own strength, 0 to 16 ([RayTracing] BounceStrength)
            const auto text = std::string(command.substr(19));
            char* end = nullptr;
            const double value = std::strtod(text.c_str(), &end);
            if (text.empty() || *end || !(value >= 0) || value > 16.0) {
                Error(client, "expected a strength from 0 to 16");
            } else {
                rtBounceStrengthRequest.store(int(value * 1000 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("indirect-strength ") || command.starts_with("occlusion-strength ")) {
            // A strength from 0 to 16 for the indirect light, 0 to 1 for the occlusion
            const bool occlusion = command[0] == 'o';
            const auto text = std::string(command.substr(occlusion ? 19 : 18));
            char* end = nullptr;
            const double value = std::strtod(text.c_str(), &end);
            if (text.empty() || *end || !(value >= 0) || value > (occlusion ? 1.0 : 16.0)) {
                Error(client, "expected a strength in range");
            } else {
                (occlusion ? occlusionStrengthRequest : indirectStrengthRequest).store(int(value * 1000 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command == "skin-mask on" || command == "skin-mask off") {
            skinMaskRequest.store(command == "skin-mask on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("skin-scatter ")) {
            // Strength 0-1 and width in game units 0.2-8
            const std::string text(command.substr(13));
            char* end = nullptr;
            const double strength = std::strtod(text.c_str(), &end);
            char* last = nullptr;
            const double width = std::strtod(end, &last);
            if (end == text.c_str() || last == end || *last || !(strength >= 0) || strength > 1 || !(width >= 0.2) || width > 8) {
                Error(client, "expected strength 0-1 and width 0.2-8 game units");
            } else {
                skinScatterRequest.store(int(strength * 1000 + 0.5), std::memory_order_relaxed);
                skinWidthRequest.store(int(width * 1000 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command == "nr on" || command == "nr off") {
            nrRequest.store(command == "nr on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "fg on" || command == "fg off") {
            fgRequest.store(command == "fg on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("nr-passes ")) {
            unsigned passes = 0;
            if (!ParseUnsigned(command.substr(10), passes) || passes < 1 || passes > 4) {
                Error(client, "expected 1-4");
            } else {
                nrPassesRequest.store(int(passes), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("nr-style ")) {
            unsigned style = 0;
            if (!ParseUnsigned(command.substr(9), style) || style > 2) {
                Error(client, "expected 0-2");
            } else {
                nrStyleRequest.store(int(style), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("nr-intensity ")) {
            const std::string text(command.substr(13));
            char* end = nullptr;
            const double val = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || *end || !(val >= 0.0) || val > 2.0) {
                Error(client, "expected 0-2");
            } else {
                nrIntensityMilli.store(int(val * 1000.0 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command == "nr-interleave on" || command == "nr-interleave off") {
            nrInterleaveRequest.store(command == "nr-interleave on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("nr-halo ")) {
            const std::string text(command.substr(8));
            char* end = nullptr;
            const double val = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || *end || !(val >= 0.0) || val > 1.0) {
                Error(client, "expected 0-1");
            } else {
                nrHaloMilli.store(int(val * 1000.0 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command == "dxr-nrd on" || command == "dxr-nrd off") {
            dxrNrdEnabled.store(command == "dxr-nrd on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "dxr-reservoirs on" || command == "dxr-reservoirs off") {
            dxrReservoirsEnabled.store(command == "dxr-reservoirs on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command == "dxr-probes on" || command == "dxr-probes off") {
            dxrProbesEnabled.store(command == "dxr-probes on" ? 1 : 0, std::memory_order_relaxed);
            SendStatus(client, true);
        } else if (command.starts_with("dxr-roughness ")) {
            const std::string text(command.substr(14));
            char* end = nullptr;
            const double val = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || *end || !(val >= 0.05) || val > 1.0) {
                Error(client, "expected 0.05-1.0");
            } else {
                dxrFullRoughnessMilli.store(int(val * 1000.0 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("dxr-ambient ")) {
            const std::string text(command.substr(12));
            char* end = nullptr;
            const double val = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || *end || !(val >= 0.0) || val > 1.0) {
                Error(client, "expected 0-1");
            } else {
                dxrAmbientMilli.store(int(val * 1000.0 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("dxr-light-scale ")) {
            const std::string text(command.substr(16));
            char* end = nullptr;
            const double val = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || *end || !(val >= 0.0) || val > 50.0) {
                Error(client, "expected 0-50");
            } else {
                dxrLightScaleMilli.store(int(val * 1000.0 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command.starts_with("dxr-emissive-scale ")) {
            const std::string text(command.substr(19));
            char* end = nullptr;
            const double val = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || *end || !(val >= 0.0) || val > 50.0) {
                Error(client, "expected 0-50");
            } else {
                dxrEmissiveScaleMilli.store(int(val * 1000.0 + 0.5), std::memory_order_relaxed);
                SendStatus(client, true);
            }
        } else if (command == "log render") {
            SendFile(client, renderLog, MaxLogBytes, true);
        } else if (command == "log dxvk") {
            SendFile(client, dxvkLog, MaxLogBytes, true);
        } else if (command == "log helper") {
            SendFile(client, helperLog, MaxLogBytes, true);
        } else if (command.starts_with("snapshot ")) {
            ReadSnapshot(client, command.substr(9));
        } else if (command.starts_with("memory ")) {
            ReadMemory(client, command.substr(7));
        } else {
            Error(client, "unknown command");
        }
        return;
    }
    Error(client, "request too long");
}

inline DWORD WINAPI AcceptClients(void* state)
{
    const auto listener = reinterpret_cast<SOCKET>(state);
    for (;;) {
        const SOCKET client = accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) break;
        Serve(client);
        closesocket(client);
    }
    closesocket(listener);
    WSACleanup();
    return 0;
}

inline bool Start(HMODULE module, unsigned port)
{
    pluginModule = module;
    if (!SiblingPath(module, L"FEAR.RenderFix.log", renderLog) ||
        !SiblingPath(nullptr, L"FEAR_d3d9.log", dxvkLog) ||
        !SiblingPath(module, L"FEAR.RenderFix.Helper.log", helperLog)) return false;

    imageBase = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
    if (imageBase) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBase);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 &&
            dos->e_lfanew <= 0x1000 - static_cast<LONG>(sizeof(IMAGE_NT_HEADERS))) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(imageBase + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) imageSize = nt->OptionalHeader.SizeOfImage;
        }
    }

    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener != INVALID_SOCKET) {
        const BOOL exclusive = TRUE;
        setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        local.sin_port = htons(static_cast<u_short>(port));
        if (bind(listener, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0 && listen(listener, 2) == 0) {
            HANDLE worker = CreateThread(nullptr, 0, AcceptClients, reinterpret_cast<void*>(listener), 0, nullptr);
            if (worker) {
                CloseHandle(worker);
                return true;
            }
        }
        closesocket(listener);
    }
    WSACleanup();
    return false;
}

} // namespace live_server
