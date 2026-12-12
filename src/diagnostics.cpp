#define WIN32_LEAN_AND_MEAN
#define CINTERFACE
#define COBJMACROS
#include "live_server.hpp"
#include <windows.h>
#include <d3d9.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <new>
#include <unordered_set>

#include "cas_bytecode.hpp"
#include "contact_shadows.hpp"
#include "detail_texture.hpp"
#include "dxvk_bridge.hpp"
#include "effects_depth_bytecode.hpp"
#include "fx_effects.hpp"
#include "fsr_camera.hpp"
#include "gbuffer.hpp"
#include "fsr_client.hpp"
#include "fsr_live_input.hpp"
#include "fsr_live_launch.hpp"
#include "indirect_light_bytecode.hpp"
#include "indirect_composite_bytecode.hpp"
#include "light_scan.hpp"
#include "material_filtering.hpp"
#include "object_motion.hpp"
#include "process_memory.hpp"
#include "reflection_filter.hpp"
#include "rt_link.hpp"
#include "rt_color.hpp"
#include "rt_scene.hpp"
#include "screen_reflections_bytecode.hpp"
#include "shader_bytecode.hpp"
#include "skin_scatter_bytecode.hpp"
#include "surface_dump.hpp"
#include "temporal_noise.hpp"
#include "vertex_jitter.hpp"
#include "volumetric_clouds.hpp"

namespace {

constexpr wchar_t LogName[] = L"FEAR.RenderDiagnostics.log";
constexpr wchar_t CaptureRequestName[] = L"FEAR.RenderDiagnostics.request";
constexpr wchar_t FsrReplayExecutable[] = L"fsr\\FEAR.FsrReplay.exe";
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

// Every distinct camera the scene's shader draws used during a capture: FSR's motion comes from the first one
// read by a depth-sampling draw, and a sky or first-person camera there would move the whole frame wrongly.
struct CameraCandidate {
    double eye[3];
    double nearPlane, farPlane, verticalFov;
    std::uint64_t vertexShader;
    unsigned firstDraw, draws, depthWriteDraws;
    bool probe; // holds the draw whose camera the live FSR probe takes
};

struct CameraCensus {
    std::array<CameraCandidate, 12> candidates{};
    unsigned count = 0, draws = 0, failed = 0;
    bool probed = false;
};

struct DepthEncoder {
    std::uint64_t shader = 0;
    float inverseScale = 0.0f;
};

struct MaterialSample {
    std::uint64_t shader;
    unsigned slot;
    material_filtering::Sampler sampler;
};

struct LightSample {
    std::uint64_t pixelShader;
    std::uint64_t vertexShader;
    float position[3];
    float radius;
    float screen[2];
    float clipW;
    bool depthReady;
    bool afterSceneCopy;
    DWORD srcBlend;
    DWORD dstBlend;
    DWORD stencil;
};

struct ReplayCapture {
    bool requested = false;
    unsigned frames = 0;
    HANDLE mapping = nullptr;
    fsr_live::Input* input = nullptr;
    LARGE_INTEGER firstFrame{};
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
bool replayKeyWasDown = false;
bool fsrKeyWasDown = false;
bool anisotropyKeyWasDown = false;
bool contactKeyWasDown = false;
bool cloudsKeyWasDown = false;
// The ray-traced views over FSR's output: 0 off, 1 occlusion left half, 2 whole frame, 3 alignment, 4 bounce,
// 5 reflections. Ctrl+Shift+F5 cycles them.
std::uint32_t rtView = 0;
bool rtViewKeyWasDown = false;
bool rtEnabled = false; // [RayTracing] Enabled, as buffer_census::copyBuffers further down
bool rtAmbientOcclusion = false; // [RayTracing] AmbientOcclusion: the traced occlusion takes the screen-space one's place
bool rtBounce = false; // [RayTracing] Bounce: the traced bounce takes the screen-space one's place
// [RayTracing] BounceOverAmbient: the traced bounce lights a surface only beyond the game's own ambient light there
// The share of it, 0 to 1: at 1 a vending machine's green glow on the floor, weaker than the floor's ambient, was gone
float rtBounceOverAmbient = 0.25f;
unsigned rtAmbientOnlyCopies = 0; // frames the ambient-only copy was taken, since the last log line
// [RayTracing] BounceEmissive: the traced bounce's light from glowing surfaces, times this
float rtBounceEmissive = 6.0f;
// [RayTracing] AmbientScale: 1.0 matches our standalone shaders' clean linear ambient; Sikkmod v3's env-map ambient
// needs ~pi (3.14159). Live: rt-ambient-scale.
float rtAmbientScale = 1.0f;
bool rtAmbientOnlyCopied = false; // this frame's scene as the ambient pass left it is in the ambient-only copy
IDirect3DTexture9* RtAmbientOnlyToApply(UINT width, UINT height);
bool rtReflections = false, rtLampShadows = false, rtLampLight = false;
// [RayTracing] FastReflections: on the reflections' full grid smooth receivers trace in a checkerboard, half of them a
// frame, and with ScreenReflectionsBlur 0 those of roughness 0.75 and over (half faded out) one ray a 2x2 block
bool rtFastReflections = true;
unsigned rtQuality = 2, rtEffects = 3, rtBudget = 10;
float rtSkySeconds = 0;
wchar_t rtSettingsPath[MAX_PATH]{};
std::uint32_t rtSkip = 0; // live rt-skip: trace parts left out for a cost measurement
bool rtCharacters = true; // [RayTracing] Characters: characters and bodies in the traced scene
std::vector<rt_link::Light> rtFrameLights;
std::vector<rt_link::Particle> rtFrameParticles;
// [RayTracing] LightRadius: kept level lamps whose reach comes this close to the eye light the rays (game units)
float rtLightRadius = 3000.0f;
std::array<rt_link::Light, rt_link::ShadowLights> rtShadowLights{};
unsigned rtShadowLightCount = 0;
fsr_live::Matrix rtLightingPreviousCamera{};
std::array<float, 2> rtLightingPreviousJitter{};
IDirect3DTexture9* RtOcclusionForFrame(IDirect3DDevice9* device);
IDirect3DTexture9* RtBounceForFrame(IDirect3DDevice9* device);
IDirect3DTexture9* RtReflectionForFrame(IDirect3DDevice9* device);
IDirect3DTexture9* RtShadowsForFrame(IDirect3DDevice9* device);
// The textures are usable only in the scene-end call that submitted their depth and camera.
struct FrameDiffuse {
    IDirect3DTexture9* occlusion = nullptr;
    IDirect3DTexture9* bounce = nullptr;
    bool payloadWritten = false;
    double cpuMs = 0;
};
IDirect3DTexture9* RtReflectionToApply(UINT width, UINT height);
IDirect3DTexture9* RtShadowsToApply();
void RtCopied(bool reflection, bool shadows);
void ReleaseRtOutputs();
bool requestSeen = false;
ReplayCapture replayCapture;
std::array<MaterialSample, 32> materialSamples;
std::array<LightSample, 32> lightSamples;
unsigned materialSampleCount = 0;
unsigned lightSampleCount = 0;
DWORD anisotropy = 0;
DWORD anisotropyOn = 8;
DWORD capturedAnisotropy = 0;
bool contactEnabled = false;
float contactStrength = 0.9f;  // how dark a full contact shadow makes the light's own contribution
float contactLength = 32.0f;   // game units traced towards the light
// [ContactShadows] Flashlight: the flashlight's light (a lamp within FlashlightReach of the eye) traced through the depth
// all the way to it, so things cast their shadow in its beam; live flashlight-shadows on|off
bool flashlightShadows = true;
constexpr float FlashlightReach = 64.0f;
std::array<double, 3> contactEye{}; // this frame's eye, for telling the flashlight from the other lamps
bool contactEyeKnown = false;
unsigned contactShadowDraws = 0;
std::uint64_t contactTarget = live_server::AllContactLights;
std::array<std::array<float, 3>, 256> contactSources{};
unsigned contactSourceCount = 0;
contact_shadows::Shaders contactShaders, lampShadowShaders{true};
volumetric_clouds::Resources cloudResources;
bool cloudsEnabled = true;
float cloudCoverage = 0.4f;
float cloudOpacity = 1.0f;
ULONGLONG cloudFrameTime = 0;
unsigned cloudFrameIndex = 0;
bool skyProbeFrame = false;
bool skyProbeAutoDone = false;
unsigned skyProbeRemaining = 0;
unsigned skyCloudSkipWindow = 0;
unsigned backbufferDrawsThisFrame = 0;
bool skyCloudsDrawnThisFrame = false;
vertex_jitter::Shaders vertexJitterShaders;
temporal_noise::Shaders noiseShaders;
detail_texture::Shaders detailShaders;
bool detailEnabled = true;
bool bicubicEnabled = true;              // FusionFix's bicubic filter where the diffuse map is magnified
float specularAntialias = 1.0f;          // FusionFix's specular AA: strength, 0 off
float specularAntialiasLimit = 0.3f;     // the most of the gloss it takes off
detail_texture::Settings detailSettings;
detail_texture::Scores detailScores;
unsigned detailScoresLogged = 0;
bool temporalNoiseEnabled = true;

// Object motion for FSR, see object_motion.hpp: a render target of the render size bound as the second target during
// Sikkmod's depth-pass draws only
struct ObjectMotion {
    bool enabled = true;           // ini [FSR] ObjectMotion
    object_motion::Shaders shaders;
    object_motion::History history;
    IDirect3DDevice9* device = nullptr;
    IDirect3DTexture9* texture = nullptr;
    IDirect3DSurface9* surface = nullptr;
    UINT width = 0, height = 0;
    bool bound = false;            // second render target now
    bool cleared = false;          // this frame
    bool written = false;          // this frame
    unsigned draws = 0, matched = 0, skipped = 0; // since the last statistics line
    std::array<std::uint64_t, 8> unsupported{};   // depth shaders without a motion copy, logged once
    bool reported = false;
};
ObjectMotion motion;

// The extra render targets: the motion target during Sikkmod's depth pass, the G-buffer during its
// ambient pass, nothing for any other draw. Bound only when they change, so consecutive draws of one pass keep them.
std::array<IDirect3DSurface9*, 3> extraTargets{};

bool BindExtraTargets(IDirect3DDevice9* device, IDirect3DSurface9* second, IDirect3DSurface9* third,
    IDirect3DSurface9* fourth = nullptr)
{
    const std::array<IDirect3DSurface9*, 3> wanted{second, third, fourth};
    for (DWORD i = 0; i < wanted.size(); ++i) {
        if (extraTargets[i] == wanted[i]) continue;
        if (FAILED(original.SetRenderTarget(device, i + 1, wanted[i]))) return false;
        extraTargets[i] = wanted[i];
    }
    return true;
}

void UnbindMotion(IDirect3DDevice9* device)
{
    for (DWORD i = 0; i < extraTargets.size(); ++i) {
        if (!extraTargets[i]) continue;
        original.SetRenderTarget(device, i + 1, nullptr);
        extraTargets[i] = nullptr;
    }
}

// The G-buffer on the side, see gbuffer.hpp: normals, albedo and specular from Sikkmod's ambient pass
struct GBuffer {
    IDirect3DDevice9* device = nullptr;
    UINT width = 0, height = 0;
    IDirect3DTexture9* textures[3]{};  // world normal, albedo, specular
    IDirect3DSurface9* surfaces[3]{};
    gbuffer::Shaders shaders;
    bool cleared = false, written = false; // this frame
    bool srgb = false;                     // the ambient pass wrote through sRGB conversion: read the targets back with it
    bool specularWritten = false, specularUnavailable = false, specularSrgb = false;
    unsigned skinnedDraws = 0;             // this frame's skinned models in it (the skin scatter runs only with some)
    bool failed = false, reported = false, skinnedReported = false;
};
GBuffer gbufferTargets;

void ReleaseGBuffer()
{
    for (unsigned i = 0; i < std::size(gbufferTargets.textures); ++i) {
        if (gbufferTargets.surfaces[i]) IDirect3DSurface9_Release(gbufferTargets.surfaces[i]);
        if (gbufferTargets.textures[i]) IDirect3DTexture9_Release(gbufferTargets.textures[i]);
        gbufferTargets.surfaces[i] = nullptr;
        gbufferTargets.textures[i] = nullptr;
    }
    gbufferTargets.shaders.Reset();
    gbufferTargets.width = gbufferTargets.height = 0;
    gbufferTargets.cleared = gbufferTargets.written = false;
    gbufferTargets.specularWritten = gbufferTargets.specularUnavailable = false;
    extraTargets = {};
}

void ReleaseMotion()
{
    motion.bound = false;
    extraTargets = {};
    if (motion.surface) IDirect3DSurface9_Release(motion.surface);
    if (motion.texture) IDirect3DTexture9_Release(motion.texture);
    motion.surface = nullptr;
    motion.texture = nullptr;
    motion.width = motion.height = 0;
    motion.shaders.Reset();
    motion.history.Clear();
    motion.cleared = motion.written = false;
}
bool indirectLightEnabled = false;
unsigned indirectFrame = 0;
// FusionFix's GTAO over the whole scene: the seams where surfaces meet darken as much as they are closed in
bool occlusionEnabled = false;
float occlusionStrength = 1.0f;
float occlusionRadius = 200.0f;  // game units (FusionFix uses 1.125 m)
float occlusionThin = 0.5f;      // thin occluder compensation, FusionFix's default
float skinScatterStrength = 1.0f; // skin_scatter.hlsl: 0 off, 1 the full scatter
float skinScatterWidth = 1.5f;    // how far red light travels under skin, in game units (100 = 1 m)
bool skinScatterMask = false;     // debug view: skin in red, the rest dimmed
float indirectLightStrength = 8.0f;
// [RayTracing] BounceStrength: the DXR bounce's in the composite. It is HDR light matched to the screen's brightness,
// so near 1 is the physical amount; [Lighting] IndirectLight stays for the much dimmer screen-space bounce
float rtBounceStrength = 1.0f;
// The indirect light's trace: rays marched through the depth (IndirectRayTrace) or taps around the pixel (IndirectTrace)
bool indirectRays = true;
float indirectRayLength = 300.0f;    // game units (100 = 1 m)
float indirectRayThickness = 20.0f;  // how far behind a surface a ray still counts as hitting it, game units
float indirectRayFeedback = 1.0f;    // share of last frame's bounce a hit gives back (0 one bounce)
// ReShade FX effects on DXVK's Vulkan device before the HUD and FSR (fx_effects.hpp, fx_runtime.hpp)
bool effectsEnabled = false;
bool effectsReplaceIndirect = true;  // our indirect light and AO step aside while the effects run
float effectsFarPlane = 20000.0f;    // game units: the depth the effects see as their far plane
fx_runtime::Settings effectsSettings;
std::string effectsFovDefinition = "_MARTYSMODS_GLOBAL_FOV"; // filled with the camera's vertical field of view
bool EffectsTakeOver();
bool reflectionFilterEnabled = false;
bool screenReflectionsEnabled = false;
float screenReflectionStrength = 1.0f;
// [Lighting] ScreenReflectionsFullRes: the roughness below which a receiver traces its own SSR ray (0: none)
float screenReflectionFullRoughness = 0.6f;
// [Lighting] ScreenReflectionsBlur: how much a receiver's roughness blurs its screen reflection (0 sharp, 1 full lobe)
float screenReflectionBlur = 0.0f;
// [Lighting] ReflectionReactive: FSR's reactive mask on reflective surfaces at most, 0 off
float reflectionReactive = 0.5f;

// Below this roughness a receiver traces its own reflection ray, SSR's and DXR's; above it one at every second pixel both
// ways, spread over the rest. That only holds while the hits blur by roughness: with [Lighting] ScreenReflectionsBlur 0
// a rough partition's reflection is as sharp as a mirror's, and the half-size grid showed as a 2x2 checker with a
// dotted edge (a brushed partition at roughness 0.66). Then every receiver traces its own ray
// With [RayTracing] FastReflections, from 0.75 on (the composite fades reflections out from 0.7 to 0.8, so half shows)
// the 2x2 grid is kept even when sharp: there it is half hidden, and those receivers are the commonest rough ones
float ReflectionFullRoughness()
{
    return screenReflectionBlur < 0.05f ? (rtFastReflections ? 0.75f : 2.0f) : screenReflectionFullRoughness;
}
reflection_filter::SceneCopy reflectionScene;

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

// ---------------------------------------------------------------------------------------------
// Upscaling to the screen. The swap chain gets the output size while the game renders at the resolution it chose into a
// stand-in back buffer and depth buffer of that size, which it gets in place of the real ones. FSR fills the real back
// buffer at the end of the scene (LiveSceneEnd); what the game draws after it (the HUD) goes to a transparent layer that is
// laid over FSR's output at Present. A frame without FSR is stretched from the stand-in.

struct RenderScale {
    bool wanted = false;                       // ini [FSR] Upscale
    UINT requestedWidth = 0;                   // ini, 0 = the screen (fullscreen) or the window's client area
    UINT requestedHeight = 0;
    bool createSeen = false;                   // the game's CreateDevice came through the hook
    bool active = false;
    IDirect3DDevice9* device = nullptr;
    UINT renderWidth = 0, renderHeight = 0, outputWidth = 0, outputHeight = 0;
    IDirect3DSurface9* standIn = nullptr;      // the game's back buffer
    IDirect3DSurface9* standInDepth = nullptr; // the game's automatic depth buffer
    IDirect3DTexture9* hud = nullptr;          // what is drawn after FSR, premultiplied over transparent black
    IDirect3DSurface9* hudSurface = nullptr;
    IDirect3DStateBlock9* state = nullptr;     // the game's state around the HUD composite
    IDirect3DSurface9* generated = nullptr;
    IDirect3DSurface9* savedFrame = nullptr;
    bool intermediateReady = false;
    bool hudPhase = false;
    unsigned hudFailures = 0;
};

RenderScale scale;
IDirect3D9Vtbl originalD3d;

struct SceneFilterResources {
    IDirect3DDevice9* device = nullptr;
    D3DSURFACE_DESC desc{};
    IDirect3DTexture9* input = nullptr;
    IDirect3DSurface9* surface = nullptr;
    IDirect3DStateBlock9* state = nullptr;
    IDirect3DPixelShader9* shader = nullptr;
    IDirect3DPixelShader9* indirect[5]{}; // trace, temporal, composite, ambient occlusion trace, ray trace
    IDirect3DPixelShader9* skin = nullptr;  // skin_scatter.hlsl, both directions
    IDirect3DPixelShader9* reflections[2]{};
    IDirect3DTexture9* reflectionTrace = nullptr;
    IDirect3DSurface9* reflectionSurface = nullptr;
    bool reflectionFailed = false, reflectionReported = false, reflectionHealthy = false;
    bool ready = false;
    bool reported = false;
    bool indirectReported = false;
};

SceneFilterResources cas;
float casStrength = 0.0f;

void ReleaseCas()
{
    if (cas.state) IDirect3DStateBlock9_Release(cas.state);
    if (cas.shader) IDirect3DPixelShader9_Release(cas.shader);
    for (auto* shader : cas.indirect)
        if (shader) IDirect3DPixelShader9_Release(shader);
    if (cas.skin) IDirect3DPixelShader9_Release(cas.skin);
    for (auto* shader : cas.reflections)
        if (shader) IDirect3DPixelShader9_Release(shader);
    if (cas.reflectionSurface) IDirect3DSurface9_Release(cas.reflectionSurface);
    if (cas.reflectionTrace) IDirect3DTexture9_Release(cas.reflectionTrace);
    if (cas.surface) IDirect3DSurface9_Release(cas.surface);
    if (cas.input) IDirect3DTexture9_Release(cas.input);
    cas = {};
}

bool LiveWroteOutput();

// The real swap chain for the game's parameters, when there is a larger output to upscale to
bool ScaledParameters(IDirect3D9* d3d, UINT adapter, HWND focus, const D3DPRESENT_PARAMETERS& game, D3DPRESENT_PARAMETERS& real)
{
    real = game;
    if (!scale.wanted) return false;
    D3DDISPLAYMODE mode{};
    const bool haveMode = SUCCEEDED(IDirect3D9_GetAdapterDisplayMode(d3d, adapter, &mode));
    UINT width = scale.requestedWidth, height = scale.requestedHeight;
    if (!width || !height) {
        width = height = 0;
        if (!game.Windowed && haveMode) {
            width = mode.Width;
            height = mode.Height;
        } else if (game.Windowed) {
            RECT client{};
            const HWND window = game.hDeviceWindow ? game.hDeviceWindow : focus;
            if (window && GetClientRect(window, &client)) {
                width = static_cast<UINT>(client.right);
                height = static_cast<UINT>(client.bottom);
            }
        }
    }
    const char* skip = nullptr;
    if (game.MultiSampleType != D3DMULTISAMPLE_NONE) skip = "multisampling";
    else if (!game.BackBufferWidth || !game.BackBufferHeight) skip = "default-size";
    else if (width <= game.BackBufferWidth || height <= game.BackBufferHeight) skip = "output-not-larger";
    else if (!fsr_live::ValidSize(game.BackBufferWidth, game.BackBufferHeight) || width > fsr_live::MaxOutputExtent ||
        height > fsr_live::MaxOutputExtent || width > 3 * game.BackBufferWidth || height > 3 * game.BackBufferHeight) skip = "ratio";
    Log("status stage=render-scale game=%ux%u windowed=%d format=%u auto_depth=%d:%u refresh=%u output=%ux%u%s%s",
        game.BackBufferWidth, game.BackBufferHeight, game.Windowed, unsigned(game.BackBufferFormat), game.EnableAutoDepthStencil,
        unsigned(game.AutoDepthStencilFormat), game.FullScreen_RefreshRateInHz, width, height, skip ? " skip=" : "", skip ? skip : "");
    if (skip) return false;
    real.BackBufferWidth = width;
    real.BackBufferHeight = height;
    real.EnableAutoDepthStencil = FALSE;
    real.Flags &= ~DWORD(D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL);
    if (!real.Windowed) real.FullScreen_RefreshRateInHz = haveMode && width == mode.Width && height == mode.Height ? mode.RefreshRate : 0;
    return true;
}

void EndScale()
{
    for (auto** surface : {&scale.standIn, &scale.standInDepth, &scale.hudSurface, &scale.generated, &scale.savedFrame}) {
        if (*surface) IDirect3DSurface9_Release(*surface);
        *surface = nullptr;
    }
    if (scale.hud) IDirect3DTexture9_Release(scale.hud);
    scale.hud = nullptr;
    if (scale.state) IDirect3DStateBlock9_Release(scale.state);
    scale.state = nullptr;
    scale.active = false;
    scale.intermediateReady = false;
    scale.hudPhase = false;
}

// The stand-ins of a device whose swap chain was made with ScaledParameters, bound in place of the real ones
bool BeginScale(IDirect3DDevice9* device, const D3DPRESENT_PARAMETERS& game, const D3DPRESENT_PARAMETERS& real)
{
    EndScale();
    scale.device = device;
    IDirect3DSurface9* backBuffer = nullptr;
    D3DSURFACE_DESC desc{};
    if (FAILED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer) return false;
    const HRESULT described = IDirect3DSurface9_GetDesc(backBuffer, &desc);
    IDirect3DSurface9_Release(backBuffer);
    if (FAILED(described)) return false;

    const UINT width = game.BackBufferWidth, height = game.BackBufferHeight;
    HRESULT result = IDirect3DDevice9_CreateRenderTarget(device, width, height, desc.Format, D3DMULTISAMPLE_NONE, 0,
        (game.Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) != 0, &scale.standIn, nullptr);
    if (SUCCEEDED(result) && game.EnableAutoDepthStencil) {
        result = IDirect3DDevice9_CreateDepthStencilSurface(device, width, height, game.AutoDepthStencilFormat, D3DMULTISAMPLE_NONE,
            0, (game.Flags & D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL) != 0, &scale.standInDepth, nullptr);
    }
    if (SUCCEEDED(result)) {
        result = IDirect3DDevice9_CreateTexture(device, width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
            &scale.hud, nullptr);
    }
    if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(scale.hud, 0, &scale.hudSurface);
    if (SUCCEEDED(result)) result = original.SetRenderTarget(device, 0, scale.standIn);
    if (SUCCEEDED(result)) result = original.SetDepthStencilSurface(device, scale.standInDepth);
    if (FAILED(result)) {
        Log("error stage=render-scale-stand-ins hresult=0x%08X", unsigned(result));
        EndScale();
        return false;
    }
    scale.renderWidth = width;
    scale.renderHeight = height;
    scale.outputWidth = real.BackBufferWidth;
    scale.outputHeight = real.BackBufferHeight;
    scale.active = true;
    Log("status stage=render-scale-on render=%ux%u output=%ux%u format=%u", width, height, scale.outputWidth, scale.outputHeight,
        unsigned(desc.Format));
    return true;
}

// The game's view of its parameters after the real swap chain was made
void GameParameters(D3DPRESENT_PARAMETERS* params, const D3DPRESENT_PARAMETERS& game, const D3DPRESENT_PARAMETERS& real)
{
    *params = game;
    params->BackBufferCount = real.BackBufferCount;
    if (params->BackBufferFormat == D3DFMT_UNKNOWN) params->BackBufferFormat = real.BackBufferFormat;
}

HRESULT WINAPI ObserveCreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
    D3DPRESENT_PARAMETERS* params, IDirect3DDevice9** result)
{
    scale.createSeen = true;
    D3DPRESENT_PARAMETERS real{};
    if (params && result && ScaledParameters(d3d, adapter, focus, *params, real)) {
        const D3DPRESENT_PARAMETERS game = *params;
        HRESULT created = originalD3d.CreateDevice(d3d, adapter, type, focus, flags, &real, result);
        if (SUCCEEDED(created) && *result) {
            if (BeginScale(*result, game, real)) {
                GameParameters(params, game, real);
                return created;
            }
            IDirect3DDevice9_Release(*result);
            *result = nullptr;
        }
        Log("error stage=render-scale-create hresult=0x%08X", unsigned(created));
        *params = game;
    }
    return originalD3d.CreateDevice(d3d, adapter, type, focus, flags, params, result);
}

void ReleaseLiveDepth();
void ReleasePropDepth();
void ReleaseIndirect();
void ReleaseGBuffer();
void ReleaseEffectsDepth();

HRESULT WINAPI ObserveReset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* params)
{
    // Reset fails while a default pool resource or a state block of the device lives
    if (device == scale.device) EndScale();
    if (device == cas.device) ReleaseCas();
    ReleaseIndirect();
    ReleaseLiveDepth();
    ReleasePropDepth();
    ReleaseEffectsDepth();
    contactShaders.Reset();
    lampShadowShaders.Reset();
    ReleaseRtOutputs();
    cloudResources.Reset();
    vertexJitterShaders.Reset();
    noiseShaders.Reset();
    detailShaders.Reset();
    ReleaseGBuffer();
    detailScores.Clear();
    ReleaseMotion();
    reflectionScene.Reset();
    D3DPRESENT_PARAMETERS real{};
    IDirect3D9* d3d = nullptr;
    D3DDEVICE_CREATION_PARAMETERS creation{};
    if (params && SUCCEEDED(IDirect3DDevice9_GetDirect3D(device, &d3d)) && d3d) {
        const bool scaled = SUCCEEDED(IDirect3DDevice9_GetCreationParameters(device, &creation)) &&
            ScaledParameters(d3d, creation.AdapterOrdinal, creation.hFocusWindow, *params, real);
        IDirect3D9_Release(d3d);
        if (scaled) {
            const D3DPRESENT_PARAMETERS game = *params;
            const HRESULT reset = original.Reset(device, &real);
            if (SUCCEEDED(reset) && BeginScale(device, game, real)) {
                GameParameters(params, game, real);
                return reset;
            }
            EndScale();
            Log("error stage=render-scale-reset hresult=0x%08X", unsigned(reset));
            *params = game;
        }
    }
    return original.Reset(device, params);
}

HRESULT WINAPI ObserveGetBackBuffer(IDirect3DDevice9* device, UINT swapChain, UINT index, D3DBACKBUFFER_TYPE type,
    IDirect3DSurface9** surface)
{
    if (scale.active && device == scale.device && swapChain == 0 && index == 0 && surface) {
        IDirect3DSurface9_AddRef(scale.standIn);
        *surface = scale.standIn;
        return D3D_OK;
    }
    return original.GetBackBuffer(device, swapChain, index, type, surface);
}

HRESULT WINAPI ObserveGetRenderTarget(IDirect3DDevice9* device, DWORD slot, IDirect3DSurface9** surface)
{
    const HRESULT result = original.GetRenderTarget(device, slot, surface);
    if (SUCCEEDED(result) && slot == 0 && scale.hudPhase && device == scale.device && *surface == scale.hudSurface) {
        IDirect3DSurface9_Release(*surface);
        IDirect3DSurface9_AddRef(scale.standIn);
        *surface = scale.standIn;
    }
    return result;
}

// The scene is final: the game's back buffer becomes the transparent HUD layer
void ScaleAfterCopy(IDirect3DDevice9* device, IDirect3DSurface9* source)
{
    if (!scale.active || device != scale.device || scale.hudPhase || source != scale.standIn || !LiveWroteOutput()) return;
    scale.hudPhase = true;
    IDirect3DSurface9* current = nullptr;
    if (FAILED(original.GetRenderTarget(device, 0, &current)) || !current) return;
    const bool bound = current == scale.standIn;
    D3DVIEWPORT9 viewport{};
    DWORD scissor = FALSE;
    IDirect3DDevice9_GetViewport(device, &viewport);
    IDirect3DDevice9_GetRenderState(device, D3DRS_SCISSORTESTENABLE, &scissor);
    original.SetRenderTarget(device, 0, scale.hudSurface);
    IDirect3DDevice9_SetRenderState(device, D3DRS_SCISSORTESTENABLE, FALSE);
    IDirect3DDevice9_Clear(device, 0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
    IDirect3DDevice9_SetRenderState(device, D3DRS_SCISSORTESTENABLE, scissor);
    // When the game has another target bound, the layer takes the back buffer's place once the game binds it
    if (!bound) original.SetRenderTarget(device, 0, current);
    IDirect3DSurface9_Release(current);
    IDirect3DDevice9_SetViewport(device, &viewport);
}

// Coverage for the HUD layer: alpha accumulates as "over" for blended draws, stays for additive ones, is 1 for opaque
// ones; the colour blend stays the game's
class HudDraw {
public:
    explicit HudDraw(IDirect3DDevice9* device)
    {
        if (!scale.hudPhase || device != scale.device) return;
        device_ = device;
        for (unsigned i = 0; i < Count; ++i) IDirect3DDevice9_GetRenderState(device, States[i], &saved_[i]);
        const DWORD blend = saved_[0], destination = saved_[2];
        if (!blend) {
            Set(D3DRS_ALPHABLENDENABLE, TRUE);
            Set(D3DRS_SRCBLEND, D3DBLEND_ONE);
            Set(D3DRS_DESTBLEND, D3DBLEND_ZERO);
            Set(D3DRS_SRCBLENDALPHA, D3DBLEND_BLENDFACTOR);
            Set(D3DRS_DESTBLENDALPHA, D3DBLEND_ZERO);
            Set(D3DRS_BLENDFACTOR, 0xffffffff);
        } else if (destination == D3DBLEND_ONE) {
            Set(D3DRS_SRCBLENDALPHA, D3DBLEND_ZERO);
            Set(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
        } else {
            Set(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
            Set(D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
        }
        Set(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
        Set(D3DRS_COLORWRITEENABLE, saved_[3] | D3DCOLORWRITEENABLE_ALPHA);
    }

    ~HudDraw()
    {
        if (!device_) return;
        for (unsigned i = 0; i < Count; ++i) IDirect3DDevice9_SetRenderState(device_, States[i], saved_[i]);
    }

    HudDraw(const HudDraw&) = delete;
    HudDraw& operator=(const HudDraw&) = delete;

private:
    static constexpr unsigned Count = 8;
    static constexpr D3DRENDERSTATETYPE States[Count] = {D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND,
        D3DRS_COLORWRITEENABLE, D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA, D3DRS_DESTBLENDALPHA, D3DRS_BLENDFACTOR};
    IDirect3DDevice9* device_ = nullptr;
    DWORD saved_[Count]{};

    void Set(D3DRENDERSTATETYPE state, DWORD value) { IDirect3DDevice9_SetRenderState(device_, state, value); }
};

HRESULT DrawFullscreenQuad(IDirect3DDevice9* device, UINT width, UINT height)
{
    struct Vertex {
        float x, y, z, rhw, u, v;
    };
    const float right = float(width) - 0.5f, bottom = float(height) - 0.5f;
    const Vertex quad[4] = {
        {-0.5f, -0.5f, 0, 1, 0, 0}, {right, -0.5f, 0, 1, 1, 0}, {-0.5f, bottom, 0, 1, 0, 1}, {right, bottom, 0, 1, 1, 1}};
    return original.DrawPrimitiveUP(device, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex));
}

// The HUD layer, premultiplied, over FSR's output in the real back buffer
bool DrawHud(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer)
{
    if (!scale.state && FAILED(IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &scale.state))) {
        scale.state = nullptr;
        return false;
    }
    if (FAILED(IDirect3DStateBlock9_Capture(scale.state))) return false;
    D3DVIEWPORT9 viewport{};
    IDirect3DDevice9_GetViewport(device, &viewport);
    IDirect3DSurface9* depth = nullptr;
    IDirect3DDevice9_GetDepthStencilSurface(device, &depth);

    original.SetRenderTarget(device, 0, backBuffer);
    original.SetDepthStencilSurface(device, nullptr);
    IDirect3DDevice9_SetVertexShader(device, nullptr);
    IDirect3DDevice9_SetPixelShader(device, nullptr);
    IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW | D3DFVF_TEX1);
    IDirect3DDevice9_SetTexture(device, 0, reinterpret_cast<IDirect3DBaseTexture9*>(scale.hud));
    const std::pair<D3DTEXTURESTAGESTATETYPE, DWORD> stages[] = {
        {D3DTSS_COLOROP, D3DTOP_SELECTARG1}, {D3DTSS_COLORARG1, D3DTA_TEXTURE}, {D3DTSS_ALPHAOP, D3DTOP_SELECTARG1},
        {D3DTSS_ALPHAARG1, D3DTA_TEXTURE}, {D3DTSS_TEXCOORDINDEX, 0}, {D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE}};
    for (const auto& [state, value] : stages) IDirect3DDevice9_SetTextureStageState(device, 0, state, value);
    IDirect3DDevice9_SetTextureStageState(device, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    IDirect3DDevice9_SetTextureStageState(device, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    const std::pair<D3DSAMPLERSTATETYPE, DWORD> samplers[] = {
        {D3DSAMP_MINFILTER, D3DTEXF_LINEAR}, {D3DSAMP_MAGFILTER, D3DTEXF_LINEAR}, {D3DSAMP_MIPFILTER, D3DTEXF_NONE},
        {D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP}, {D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP}, {D3DSAMP_SRGBTEXTURE, FALSE}};
    for (const auto& [state, value] : samplers) IDirect3DDevice9_SetSamplerState(device, 0, state, value);
    const std::pair<D3DRENDERSTATETYPE, DWORD> states[] = {
        {D3DRS_ZENABLE, FALSE}, {D3DRS_ZWRITEENABLE, FALSE}, {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_ALPHABLENDENABLE, TRUE},
        {D3DRS_SRCBLEND, D3DBLEND_ONE}, {D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA}, {D3DRS_BLENDOP, D3DBLENDOP_ADD},
        {D3DRS_SEPARATEALPHABLENDENABLE, FALSE}, {D3DRS_CULLMODE, D3DCULL_NONE}, {D3DRS_STENCILENABLE, FALSE},
        {D3DRS_FOGENABLE, FALSE}, {D3DRS_LIGHTING, FALSE}, {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_COLORWRITEENABLE, 0xf},
        {D3DRS_SRGBWRITEENABLE, FALSE}, {D3DRS_FILLMODE, D3DFILL_SOLID}, {D3DRS_CLIPPLANEENABLE, 0}};
    for (const auto& [state, value] : states) IDirect3DDevice9_SetRenderState(device, state, value);

    const HRESULT drawn = DrawFullscreenQuad(device, scale.outputWidth, scale.outputHeight);

    IDirect3DStateBlock9_Apply(scale.state);
    original.SetRenderTarget(device, 0, scale.standIn);
    original.SetDepthStencilSurface(device, depth);
    if (depth) IDirect3DSurface9_Release(depth);
    IDirect3DDevice9_SetViewport(device, &viewport);
    return SUCCEEDED(drawn);
}

bool PrepareSceneFilter(IDirect3DDevice9* device, const D3DSURFACE_DESC& desc)
{
    if (cas.device == device && cas.desc.Width == desc.Width && cas.desc.Height == desc.Height && cas.desc.Format == desc.Format)
        return cas.ready;

    ReleaseCas();
    HRESULT result = IDirect3DDevice9_CreateTexture(device, desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET,
        desc.Format, D3DPOOL_DEFAULT, &cas.input, nullptr);
    if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(cas.input, 0, &cas.surface);
    if (SUCCEEDED(result)) result = IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &cas.state);
    if (FAILED(result)) {
        ReleaseCas();
        Log("error stage=scene-filter-create hresult=0x%08X", unsigned(result));
    }
    cas.device = device;
    cas.desc = desc;
    cas.ready = SUCCEEDED(result);
    return cas.ready;
}

void SetScenePassStates(IDirect3DDevice9* device)
{
    const std::pair<D3DRENDERSTATETYPE, DWORD> states[] = {
        {D3DRS_ZENABLE, FALSE}, {D3DRS_ZWRITEENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE}, {D3DRS_ALPHATESTENABLE, FALSE},
        {D3DRS_ALPHABLENDENABLE, FALSE}, {D3DRS_CULLMODE, D3DCULL_NONE}, {D3DRS_FOGENABLE, FALSE}, {D3DRS_LIGHTING, FALSE},
        {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_COLORWRITEENABLE, 0xf}, {D3DRS_SRGBWRITEENABLE, FALSE},
        {D3DRS_FILLMODE, D3DFILL_SOLID}, {D3DRS_CLIPPLANEENABLE, 0}};
    for (const auto& [state, value] : states) IDirect3DDevice9_SetRenderState(device, state, value);
    IDirect3DDevice9_SetVertexShader(device, nullptr);
    IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW | D3DFVF_TEX1);
    IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_TEXCOORDINDEX, 0);
    IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
}

void BindSceneSampler(IDirect3DDevice9* device, DWORD stage, IDirect3DBaseTexture9* texture, DWORD filter, DWORD srgb)
{
    const std::pair<D3DSAMPLERSTATETYPE, DWORD> samplers[] = {
        {D3DSAMP_MINFILTER, filter}, {D3DSAMP_MAGFILTER, filter}, {D3DSAMP_MIPFILTER, D3DTEXF_NONE},
        {D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP}, {D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP}, {D3DSAMP_SRGBTEXTURE, srgb}};
    for (const auto& [state, value] : samplers) IDirect3DDevice9_SetSamplerState(device, stage, state, value);
    original.SetTexture(device, stage, texture);
}

HRESULT DrawScenePass(IDirect3DDevice9* device, IDirect3DPixelShader9* shader, IDirect3DSurface9* target, UINT width, UINT height)
{
    HRESULT result = original.SetRenderTarget(device, 0, target);
    const D3DVIEWPORT9 viewport{0, 0, width, height, 0, 1};
    if (SUCCEEDED(result)) result = IDirect3DDevice9_SetViewport(device, &viewport);
    if (SUCCEEDED(result)) result = IDirect3DDevice9_SetPixelShader(device, shader);
    return SUCCEEDED(result) ? DrawFullscreenQuad(device, width, height) : result;
}

bool PrepareScreenReflections(IDirect3DDevice9* device, const D3DSURFACE_DESC& desc)
{
    if (!PrepareSceneFilter(device, desc) || cas.reflectionFailed) return false;
    if (cas.reflectionSurface) return true;
    HRESULT result = IDirect3DDevice9_CreatePixelShader(device, ReflectionTracePixelShader, &cas.reflections[0]);
    if (SUCCEEDED(result)) result = IDirect3DDevice9_CreatePixelShader(device, ReflectionCompositePixelShader, &cas.reflections[1]);
    // The scene's size: smooth receivers trace at every pixel, the rest at every second (screen_reflections.hlsl)
    if (SUCCEEDED(result)) result = IDirect3DDevice9_CreateTexture(device, desc.Width, desc.Height,
        1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &cas.reflectionTrace, nullptr);
    if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(cas.reflectionTrace, 0, &cas.reflectionSurface);
    if (FAILED(result)) {
        cas.reflectionFailed = true;
        Log("error stage=screen-reflections-create hresult=0x%08X", unsigned(result));
    }
    return SUCCEEDED(result);
}

void ApplyScreenReflections(IDirect3DDevice9* device, IDirect3DSurface9* source, IDirect3DTexture9* depth,
    const float (&constants)[14][4])
{
    cas.reflectionHealthy = false;
    if (!gbufferTargets.specularWritten) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool sceneStillBound = target == source;
    IDirect3DSurface9_Release(target);
    D3DSURFACE_DESC desc{};
    if (!sceneStillBound || FAILED(IDirect3DSurface9_GetDesc(source, &desc)) ||
        desc.Width != gbufferTargets.width || desc.Height != gbufferTargets.height || !PrepareScreenReflections(device, desc))
        return;
    D3DVIEWPORT9 previous{};
    HRESULT result = IDirect3DDevice9_GetViewport(device, &previous);
    if (SUCCEEDED(result)) result = IDirect3DStateBlock9_Capture(cas.state);
    if (FAILED(result)) return;
    result = original.StretchRect(device, source, nullptr, cas.surface, nullptr, D3DTEXF_NONE);
    if (FAILED(result)) return;

    SetScenePassStates(device);
    const auto bind = [&](DWORD stage, IDirect3DTexture9* texture, DWORD filter, bool srgb = false) {
        BindSceneSampler(device, stage, reinterpret_cast<IDirect3DBaseTexture9*>(texture), filter, srgb);
    };
    auto* traced = RtReflectionToApply(desc.Width, desc.Height);
    bind(0, cas.input, D3DTEXF_LINEAR);
    bind(1, depth, D3DTEXF_POINT);
    bind(2, nullptr, D3DTEXF_POINT);
    bind(6, gbufferTargets.textures[0], D3DTEXF_POINT, gbufferTargets.specularSrgb);
    bind(7, gbufferTargets.textures[1], D3DTEXF_POINT, gbufferTargets.specularSrgb);
    bind(8, gbufferTargets.textures[2], D3DTEXF_POINT, gbufferTargets.specularSrgb);
    const float gbuffer[4] = {1, screenReflectionBlur, 0, 0};
    bind(9, traced, D3DTEXF_POINT);
    // Both passes must agree on the radiance encoding. The trace stores HDR hits when the composite blends in DXR.
    // A ray up to 4000 units (its confidence fading over the last 30 %): at 850, fading from 600, a partition missed the
    // logo on the room's far wall that Sikkmod's native reflection, bound only by the screen, shows
    const float settings[4] = {screenReflectionStrength, 4000, traced ? 1.0f : 0.0f, ReflectionFullRoughness()};
    IDirect3DDevice9_SetPixelShaderConstantF(device, 0, constants[0], 13);
    IDirect3DDevice9_SetPixelShaderConstantF(device, 13, gbuffer, 1);
    IDirect3DDevice9_SetPixelShaderConstantF(device, 15, settings, 1);
    result = DrawScenePass(device, cas.reflections[0], cas.reflectionSurface, desc.Width, desc.Height);
    if (SUCCEEDED(result)) result = original.SetRenderTarget(device, 0, source);
    if (SUCCEEDED(result)) {
        bind(0, cas.input, D3DTEXF_POINT);
        result = original.SetTexture(device, 2, reinterpret_cast<IDirect3DBaseTexture9*>(cas.reflectionTrace));
        if (SUCCEEDED(result)) result = DrawScenePass(device, cas.reflections[1], source, desc.Width, desc.Height);
    }

    original.SetTexture(device, 2, nullptr);
    original.SetRenderTarget(device, 0, source);
    IDirect3DStateBlock9_Apply(cas.state);
    IDirect3DDevice9_SetViewport(device, &previous);
    cas.reflectionHealthy = SUCCEEDED(result);
    if (traced && cas.reflectionHealthy) {
        static bool reported = false;
        if (!reported) {
            Log("status stage=rt-reflections-active strength=%.2f size=%ux%u", screenReflectionStrength, desc.Width, desc.Height);
            reported = true;
        }
    }
    if (!cas.reflectionReported) {
        if (SUCCEEDED(result)) Log("status stage=screen-reflections-active strength=%.2f size=%ux%u",
            screenReflectionStrength, desc.Width, desc.Height);
        else Log("error stage=screen-reflections-draw hresult=0x%08X", unsigned(result));
        cas.reflectionReported = true;
    }
}

// The scene target is already bound before the HUD. Keep the same target and depth attachment,
// and sample a scratch copy so the pixel shader never reads the surface it writes to.
void ApplySceneFilter(IDirect3DDevice9* device, IDirect3DSurface9* source)
{
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool sceneStillBound = target == source;
    IDirect3DSurface9_Release(target);
    if (!sceneStillBound) return;

    D3DSURFACE_DESC desc{};
    if (FAILED(IDirect3DSurface9_GetDesc(source, &desc)) || !PrepareSceneFilter(device, desc)) return;
    auto*& shader = cas.shader;
    bool& reported = cas.reported;
    const char* name = "cas";
    if (!shader) {
        const HRESULT created = IDirect3DDevice9_CreatePixelShader(device, CasPixelShader, &shader);
        if (FAILED(created)) {
            if (!reported) Log("error stage=%s-shader hresult=0x%08X", name, unsigned(created));
            reported = true;
            return;
        }
    }
    D3DVIEWPORT9 previous{};
    HRESULT result = IDirect3DDevice9_GetViewport(device, &previous);
    if (SUCCEEDED(result)) result = original.StretchRect(device, source, nullptr, cas.surface, nullptr, D3DTEXF_NONE);
    if (SUCCEEDED(result)) result = IDirect3DStateBlock9_Capture(cas.state);
    if (FAILED(result)) {
        if (!reported) Log("error stage=%s-input hresult=0x%08X", name, unsigned(result));
        reported = true;
        return;
    }

    const D3DVIEWPORT9 viewport{0, 0, desc.Width, desc.Height, 0, 1};
    const float params[4] = {1.0f / float(desc.Width), 1.0f / float(desc.Height), -1.0f / (8.0f - 3.0f * casStrength), 0};
    const std::pair<D3DSAMPLERSTATETYPE, DWORD> samplers[] = {
        {D3DSAMP_MINFILTER, D3DTEXF_POINT}, {D3DSAMP_MAGFILTER, D3DTEXF_POINT}, {D3DSAMP_MIPFILTER, D3DTEXF_NONE},
        {D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP}, {D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP}, {D3DSAMP_SRGBTEXTURE, FALSE}};
    const std::pair<D3DRENDERSTATETYPE, DWORD> states[] = {
        {D3DRS_ZENABLE, FALSE}, {D3DRS_ZWRITEENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE}, {D3DRS_ALPHATESTENABLE, FALSE},
        {D3DRS_ALPHABLENDENABLE, FALSE}, {D3DRS_CULLMODE, D3DCULL_NONE}, {D3DRS_FOGENABLE, FALSE}, {D3DRS_LIGHTING, FALSE},
        {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_COLORWRITEENABLE, 0xf}, {D3DRS_SRGBWRITEENABLE, FALSE},
        {D3DRS_FILLMODE, D3DFILL_SOLID}, {D3DRS_CLIPPLANEENABLE, 0}};

    IDirect3DDevice9_SetViewport(device, &viewport);
    IDirect3DDevice9_SetVertexShader(device, nullptr);
    IDirect3DDevice9_SetPixelShader(device, shader);
    IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW | D3DFVF_TEX1);
    IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_TEXCOORDINDEX, 0);
    IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    original.SetTexture(device, 0, reinterpret_cast<IDirect3DBaseTexture9*>(cas.input));
    IDirect3DDevice9_SetPixelShaderConstantF(device, 0, params, 1);
    for (const auto& [state, value] : samplers) IDirect3DDevice9_SetSamplerState(device, 0, state, value);
    for (const auto& [state, value] : states) IDirect3DDevice9_SetRenderState(device, state, value);
    result = DrawFullscreenQuad(device, desc.Width, desc.Height);

    IDirect3DStateBlock9_Apply(cas.state);
    IDirect3DDevice9_SetViewport(device, &previous);
    if (!reported) {
        if (SUCCEEDED(result)) Log("status stage=%s-active strength=%.3f size=%ux%u", name, casStrength, desc.Width, desc.Height);
        else Log("error stage=%s-draw hresult=0x%08X", name, unsigned(result));
        reported = true;
    }
}

// The half-resolution targets of the indirect light (0-2) and of the ambient occlusion (3-5): each effect's trace and
// two histories, one read while the other is written
struct IndirectTargets {
    IDirect3DDevice9* device = nullptr;
    UINT width = 0, height = 0;    // half of the render size
    IDirect3DTexture9* textures[6]{};
    IDirect3DSurface9* surfaces[6]{};
    unsigned history = 1;          // 1 or 2: the one holding the last frame's result; the other is written (3 more for AO)
    bool bounceHistory = false, occlusionHistory = false;
    bool failed = false;
    // Full resolution, the scene's format: the skin scatter's first direction
    IDirect3DTexture9* scatter = nullptr;
    IDirect3DSurface9* scatterSurface = nullptr;
    D3DSURFACE_DESC scatterDesc{};
    bool scatterFailed = false, scatterReported = false;
};
IndirectTargets indirect;

void ReleaseIndirect()
{
    for (unsigned i = 0; i < 6; ++i) {
        if (indirect.surfaces[i]) IDirect3DSurface9_Release(indirect.surfaces[i]);
        if (indirect.textures[i]) IDirect3DTexture9_Release(indirect.textures[i]);
    }
    if (indirect.scatterSurface) IDirect3DSurface9_Release(indirect.scatterSurface);
    if (indirect.scatter) IDirect3DTexture9_Release(indirect.scatter);
    indirect = {};
}

bool PrepareIndirect(IDirect3DDevice9* device, UINT width, UINT height)
{
    if (indirect.device == device && indirect.width == width && indirect.height == height) return !indirect.failed;
    ReleaseIndirect();
    indirect.device = device;
    indirect.width = width;
    indirect.height = height;
    HRESULT result = S_OK;
    for (unsigned i = 0; i < 6 && SUCCEEDED(result); ++i) {
        result = IDirect3DDevice9_CreateTexture(device, width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F,
            D3DPOOL_DEFAULT, &indirect.textures[i], nullptr);
        if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(indirect.textures[i], 0, &indirect.surfaces[i]);
    }
    if (FAILED(result)) {
        Log("error stage=indirect-light-targets hresult=0x%08X", unsigned(result));
        ReleaseIndirect();
        indirect.device = device;
        indirect.width = width;
        indirect.height = height;
        indirect.failed = true;
    }
    return !indirect.failed;
}

// Trace and accumulate at half resolution, then add the bounce to the scene, which stays bound with its depth buffer
void ApplyIndirectPasses(IDirect3DDevice9* device, IDirect3DSurface9* source, IDirect3DTexture9* depth,
    const float (&constants)[14][4], IDirect3DTexture9* objectMotion, bool bounce, bool occlusion,
    const FrameDiffuse& diffuse)
{
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool sceneStillBound = target == source;
    IDirect3DSurface9_Release(target);
    D3DSURFACE_DESC desc{};
    if (!sceneStillBound || FAILED(IDirect3DSurface9_GetDesc(source, &desc)) || !PrepareSceneFilter(device, desc) ||
        !PrepareIndirect(device, (desc.Width + 1) / 2, (desc.Height + 1) / 2)) return;
    static const DWORD* const code[5] = {IndirectTracePixelShader, IndirectTemporalPixelShader, IndirectLightPixelShader,
        AmbientOcclusionTracePixelShader, IndirectRayTracePixelShader};
    for (unsigned i = 0; i < 5; ++i) {
        if (cas.indirect[i]) continue;
        const HRESULT created = IDirect3DDevice9_CreatePixelShader(device, code[i], &cas.indirect[i]);
        if (FAILED(created)) {
            if (!cas.indirectReported) Log("error stage=indirect-light-shader pass=%u hresult=0x%08X", i, unsigned(created));
            cas.indirectReported = true;
            return;
        }
    }
    D3DVIEWPORT9 previous{};
    HRESULT result = IDirect3DDevice9_GetViewport(device, &previous);
    if (SUCCEEDED(result)) result = original.StretchRect(device, source, nullptr, cas.surface, nullptr, D3DTEXF_NONE);
    if (SUCCEEDED(result)) result = IDirect3DStateBlock9_Capture(cas.state);
    if (FAILED(result)) {
        if (!cas.indirectReported) Log("error stage=indirect-light-input hresult=0x%08X", unsigned(result));
        cas.indirectReported = true;
        return;
    }

    SetScenePassStates(device);
    // s0 scene, s1 packed depth, s2 trace, s3 history (filtered), s4 object motion, s5 occlusion history,
    // s6 and s7 the G-buffer's normals and albedo when the ambient pass wrote it this frame
    const bool gbuffer = gbufferTargets.written && gbufferTargets.width == desc.Width && gbufferTargets.height == desc.Height;
    IDirect3DBaseTexture9* textures[8] = {reinterpret_cast<IDirect3DBaseTexture9*>(cas.input),
        reinterpret_cast<IDirect3DBaseTexture9*>(depth), nullptr, nullptr, reinterpret_cast<IDirect3DBaseTexture9*>(objectMotion),
        nullptr, gbuffer ? reinterpret_cast<IDirect3DBaseTexture9*>(gbufferTargets.textures[0]) : nullptr,
        gbuffer ? reinterpret_cast<IDirect3DBaseTexture9*>(gbufferTargets.textures[1]) : nullptr};
    for (DWORD stage = 0; stage < 8; ++stage) {
        const DWORD filter = stage == 3 ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        const DWORD srgbRead = stage >= 6 && gbuffer && gbufferTargets.srgb;
        BindSceneSampler(device, stage, textures[stage], filter, srgbRead);
    }
    IDirect3DDevice9_SetPixelShaderConstantF(device, 0, constants[0], 14);
    // y: the albedo comes back linear (written through sRGB conversion and read with it), x alone: as the shader had it
    float gbufferFlag[4] = {gbuffer ? 1.0f : 0.0f, gbuffer && gbufferTargets.srgb ? 1.0f : 0.0f, 0, 0};
    IDirect3DDevice9_SetPixelShaderConstantF(device, 13, gbufferFlag, 1);
    const float rays[4] = {indirectRayLength, indirectRayThickness, indirectRayFeedback, 0};
    IDirect3DDevice9_SetPixelShaderConstantF(device, 15, rays, 1);

    const unsigned written = 3 - indirect.history; // 1 or 2
    const auto draw = [&](IDirect3DPixelShader9* shader, IDirect3DSurface9* output, UINT width, UINT height) {
        return DrawScenePass(device, shader, output, width, height);
    };
    const auto pass = [&](unsigned shader, IDirect3DSurface9* output, UINT width, UINT height) {
        return draw(cas.indirect[shader], output, width, height);
    };
    // Each effect: its trace, then the trace blended into its history. The temporal shader serves both.
    const auto effect = [&](unsigned trace, unsigned first, bool keptHistory) {
        const float temporal[4] = {constants[3][0], keptHistory ? constants[3][1] : 0.0f, constants[3][2], constants[3][3]};
        IDirect3DDevice9_SetPixelShaderConstantF(device, 3, temporal, 1);
        HRESULT drawn = pass(trace, indirect.surfaces[first], indirect.width, indirect.height);
        if (FAILED(drawn)) return drawn;
        original.SetTexture(device, 2, reinterpret_cast<IDirect3DBaseTexture9*>(indirect.textures[first]));
        original.SetTexture(device, 3, reinterpret_cast<IDirect3DBaseTexture9*>(indirect.textures[first + indirect.history]));
        return pass(1, indirect.surfaces[first + written], indirect.width, indirect.height);
    };
    auto* tracedBounce = bounce ? diffuse.bounce : nullptr;
    auto* traced = occlusion ? diffuse.occlusion : nullptr;
    if (bounce && !tracedBounce) {
        if (indirectRays) original.SetTexture(device, 3, reinterpret_cast<IDirect3DBaseTexture9*>(indirect.textures[indirect.history]));
        result = effect(indirectRays ? 4 : 0, 0, indirect.bounceHistory);
    }
    if (SUCCEEDED(result) && occlusion && !traced) result = effect(3, 3, indirect.occlusionHistory);
    if (SUCCEEDED(result)) {
        gbufferFlag[2] = tracedBounce ? 1.0f : 0.0f;
        gbufferFlag[3] = traced ? 1.0f : 0.0f;
        IDirect3DDevice9_SetPixelShaderConstantF(device, 13, gbufferFlag, 1);
        // s8 and c14.x: the scene as the ambient pass left it, which the traced bounce adds to only beyond
        auto* ambientOnly = tracedBounce ? RtAmbientOnlyToApply(desc.Width, desc.Height) : nullptr;
        if (tracedBounce) {
            const float settings[4] = {constants[2][0], indirectLightStrength > 0 ? rtBounceStrength : 0.0f, constants[2][2], constants[2][3]};
            IDirect3DDevice9_SetPixelShaderConstantF(device, 2, settings, 1);
        }
        const float ambient[4] = {ambientOnly ? rtBounceOverAmbient : 0.0f, 0, 0, 0};
        IDirect3DDevice9_SetPixelShaderConstantF(device, 14, ambient, 1);
        BindSceneSampler(device, 8, reinterpret_cast<IDirect3DBaseTexture9*>(ambientOnly), D3DTEXF_POINT, false);
        original.SetTexture(device, 3, tracedBounce ? reinterpret_cast<IDirect3DBaseTexture9*>(tracedBounce) :
            bounce ? reinterpret_cast<IDirect3DBaseTexture9*>(indirect.textures[written]) : nullptr);
        original.SetTexture(device, 5, traced ? reinterpret_cast<IDirect3DBaseTexture9*>(traced) :
            occlusion ? reinterpret_cast<IDirect3DBaseTexture9*>(indirect.textures[3 + written]) : nullptr);
        result = pass(2, source, desc.Width, desc.Height);
        original.SetTexture(device, 8, nullptr);
    }
    // Skin scatter, on the finished scene: only with skinned models in the G-buffer this frame
    if (SUCCEEDED(result) && gbuffer && gbufferTargets.skinnedDraws && (skinScatterStrength > 0 || skinScatterMask) &&
        !indirect.scatterFailed) {
        HRESULT scattered = S_OK;
        if (!indirect.scatter || indirect.scatterDesc.Width != desc.Width || indirect.scatterDesc.Height != desc.Height ||
            indirect.scatterDesc.Format != desc.Format) {
            if (indirect.scatterSurface) IDirect3DSurface9_Release(indirect.scatterSurface);
            if (indirect.scatter) IDirect3DTexture9_Release(indirect.scatter);
            indirect.scatterSurface = nullptr;
            indirect.scatter = nullptr;
            scattered = IDirect3DDevice9_CreateTexture(device, desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, desc.Format,
                D3DPOOL_DEFAULT, &indirect.scatter, nullptr);
            if (SUCCEEDED(scattered)) scattered = IDirect3DTexture9_GetSurfaceLevel(indirect.scatter, 0, &indirect.scatterSurface);
            indirect.scatterDesc = desc;
        }
        if (SUCCEEDED(scattered) && !cas.skin) scattered = IDirect3DDevice9_CreatePixelShader(device, SkinScatterPixelShader, &cas.skin);
        // The scene as the composite left it, into the input copy that s0 still samples
        if (SUCCEEDED(scattered)) scattered = original.StretchRect(device, source, nullptr, cas.surface, nullptr, D3DTEXF_NONE);
        if (SUCCEEDED(scattered)) {
            const float across[4] = {1, 0, skinScatterWidth, skinScatterMask ? 0.0f : skinScatterStrength};
            IDirect3DDevice9_SetPixelShaderConstantF(device, 14, across, 1);
            original.SetTexture(device, 0, reinterpret_cast<IDirect3DBaseTexture9*>(cas.input));
            scattered = draw(cas.skin, indirect.scatterSurface, desc.Width, desc.Height);
        }
        if (SUCCEEDED(scattered)) {
            const float down[4] = {0, 1, skinScatterWidth, skinScatterMask ? -1.0f : skinScatterStrength};
            IDirect3DDevice9_SetPixelShaderConstantF(device, 14, down, 1);
            original.SetTexture(device, 0, reinterpret_cast<IDirect3DBaseTexture9*>(indirect.scatter));
            scattered = draw(cas.skin, source, desc.Width, desc.Height);
        }
        if (FAILED(scattered)) {
            Log("error stage=skin-scatter hresult=0x%08X", unsigned(scattered));
            indirect.scatterFailed = true;
        } else if (!indirect.scatterReported) {
            Log("status stage=skin-scatter-active strength=%.2f width=%.2f skinned_draws=%u", skinScatterStrength,
                skinScatterWidth, gbufferTargets.skinnedDraws);
            indirect.scatterReported = true;
        }
    }
    for (DWORD stage = 0; stage < 8; ++stage) original.SetTexture(device, stage, nullptr);
    original.SetRenderTarget(device, 0, source);
    IDirect3DStateBlock9_Apply(cas.state);
    IDirect3DDevice9_SetViewport(device, &previous);
    if (SUCCEEDED(result)) indirect.history = written;
    indirect.bounceHistory = SUCCEEDED(result) && bounce && !tracedBounce;
    indirect.occlusionHistory = SUCCEEDED(result) && occlusion && !traced;
    if (!cas.indirectReported) {
        if (SUCCEEDED(result)) Log("status stage=indirect-light-active bounce=%.3f rays=%d occlusion=%.3f size=%ux%u half=%ux%u",
            bounce ? indirectLightStrength : 0.0f, indirectRays, occlusion ? occlusionStrength : 0.0f, desc.Width, desc.Height,
            indirect.width, indirect.height);
        else Log("error stage=indirect-light-draw hresult=0x%08X", unsigned(result));
        cas.indirectReported = true;
    }
}

// At Present: the real back buffer gets the frame
void ScalePresent(IDirect3DDevice9* device)
{
    static bool missedReported = false;
    if (scale.wanted && !scale.createSeen && !missedReported) {
        missedReported = true;
        Log("error stage=render-scale reason=device-created-before-hooks");
    }
    if (!scale.active || device != scale.device) return;
    IDirect3DSurface9* backBuffer = nullptr;
    if (FAILED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer) return;
    if (scale.hudPhase) {
        scale.hudPhase = false;
        if (!DrawHud(device, backBuffer) && scale.hudFailures++ < 3) Log("error stage=render-scale-hud");
    } else {
        original.StretchRect(device, scale.standIn, nullptr, backBuffer, nullptr, D3DTEXF_LINEAR);
    }
    IDirect3DSurface9_Release(backBuffer);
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
    UnbindMotion(device);
    // After the scene the game's back buffer is the HUD layer
    if (slot == 0 && scale.hudPhase && device == scale.device && surface == scale.standIn) surface = scale.hudSurface;
    const HRESULT result = original.SetRenderTarget(device, slot, surface);
    if (SUCCEEDED(result) && BeginObservation(device)) {
        RecordSurface(EventKind::RenderTarget, surface, slot);
        ReleaseSRWLockExclusive(&captureLock);
    }
    return result;
}

HRESULT WINAPI ObserveDepthStencil(IDirect3DDevice9* device, IDirect3DSurface9* surface)
{
    UnbindMotion(device);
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

void LiveBeforeCopy(IDirect3DDevice9* device, IDirect3DSurface9* source, const RECT* sourceRect, IDirect3DSurface9* destination);

HRESULT WINAPI ObserveCopy(IDirect3DDevice9* device, IDirect3DSurface9* source, const RECT* sourceRect,
    IDirect3DSurface9* destination, const RECT* destinationRect, D3DTEXTUREFILTERTYPE filter)
{
    UnbindMotion(device);
    LiveBeforeCopy(device, source, sourceRect, destination);
    const HRESULT result = original.StretchRect(device, source, sourceRect, destination, destinationRect, filter);
    if (SUCCEEDED(result)) reflectionScene.Invalidate(destination);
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

CameraCensus cameraCensus;

void SampleCamera(IDirect3DDevice9* device, const shader_bytecode::Metadata& pixel)
{
    const unsigned draw = cameraCensus.draws++;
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
    fsr_live::CameraConstants constants{};
    if (FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, metadata.objectToClip, &constants.objectToClip[0][0], 4)) ||
        FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, metadata.objectToWorld, &constants.objectToWorld[0][0], 3))) return;
    fsr_live::Camera camera{};
    std::array<double, 3> eye{};
    try {
        camera = fsr_live::RecoverCamera(constants);
        // The eye projects to clip (0, 0, zIntercept, 0)
        const auto inverse = fsr_live::Inverse(camera.viewProjection);
        const double w = inverse[3][2] * camera.zIntercept;
        if (std::abs(w) <= 1e-12) throw std::runtime_error("eye at infinity");
        for (unsigned i = 0; i < 3; ++i) eye[i] = inverse[i][2] * camera.zIntercept / w;
    } catch (const std::runtime_error&) {
        ++cameraCensus.failed;
        return;
    }
    DWORD depthWrite = 0;
    IDirect3DDevice9_GetRenderState(device, D3DRS_ZWRITEENABLE, &depthWrite);
    const bool probe = !cameraCensus.probed && pixel.depthSampler >= 0 && pixel.hash != shader_bytecode::SikkmodShadowBlur;
    cameraCensus.probed |= probe;

    auto* const end = cameraCensus.candidates.data() + cameraCensus.count;
    auto* match = std::find_if(cameraCensus.candidates.data(), end, [&](const CameraCandidate& known) {
        const auto close = [](double a, double b) { return std::abs(a - b) <= 0.01 * std::max({1.0, std::abs(a), std::abs(b)}); };
        return close(known.eye[0], eye[0]) && close(known.eye[1], eye[1]) && close(known.eye[2], eye[2]) &&
            close(known.nearPlane, camera.nearPlane) && close(known.farPlane, camera.farPlane) &&
            close(known.verticalFov, camera.verticalFov);
    });
    if (match == end) {
        if (cameraCensus.count == cameraCensus.candidates.size()) return;
        *match = {{eye[0], eye[1], eye[2]}, camera.nearPlane, camera.farPlane, camera.verticalFov, metadata.hash, draw, 0, 0, false};
        ++cameraCensus.count;
    }
    ++match->draws;
    match->depthWriteDraws += depthWrite != 0;
    match->probe |= probe;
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

void LiveProbe(IDirect3DDevice9* device);

void SampleMaterialSamplers(IDirect3DDevice9* device, const shader_bytecode::Metadata& shader)
{
    for (auto slots = shader.materialSamplers; slots && materialSampleCount < materialSamples.size(); slots &= slots - 1) {
        const unsigned slot = std::countr_zero(slots);
        material_filtering::Sampler sampler;
        if (!sampler.Read(device, slot)) continue;
        const auto end = materialSamples.begin() + materialSampleCount;
        if (std::none_of(materialSamples.begin(), end, [&](const MaterialSample& sample) {
            return sample.shader == shader.hash && sample.slot == slot && sample.sampler.minFilter == sampler.minFilter &&
                sample.sampler.mipFilter == sampler.mipFilter && sample.sampler.maxAnisotropy == sampler.maxAnisotropy;
        })) {
            materialSamples[materialSampleCount++] = {shader.hash, slot, sampler};
        }
    }
}

void SampleLocalLight(IDirect3DDevice9* device, const shader_bytecode::Metadata& pixel);
std::uint16_t ActiveMaterialSamplers(IDirect3DDevice9* device);
std::uint16_t TextureSamplers(IDirect3DDevice9* device);
float TextureLodBias();

DWORD MaterialAnisotropy(IDirect3DDevice9* device)
{
    if (anisotropy <= 1) return 0;
    static IDirect3DDevice9* capsDevice = nullptr;
    static DWORD limit = 1;
    if (device != capsDevice) {
        capsDevice = device;
        limit = material_filtering::AnisotropyLimit(device);
        Log("status stage=material-anisotropy-caps max=%lu", static_cast<unsigned long>(limit));
    }
    return std::min(anisotropy, limit);
}

void ProbeDraw(IDirect3DDevice9* device)
{
    LiveProbe(device);
    if (!BeginObservation(device)) return;
    const bool needDepth = depthSample.shader.hash != shader_bytecode::SikkmodShadowBlur;
    SampleCamera(device, GetPixelShaderMetadata(device));
    if (needDepth || !geometryTransforms.recorded || !depthEncoder.shader ||
        (!replayCapture.requested && (materialSampleCount < materialSamples.size() || lightSampleCount < lightSamples.size()))) {
        const auto metadata = GetPixelShaderMetadata(device);
        if (needDepth) SampleShaderDepth(device, metadata);
        if (!geometryTransforms.recorded && metadata.depthSampler >= 0 && metadata.hash != shader_bytecode::SikkmodShadowBlur) {
            SampleGeometryTransforms(device);
        }
        if (!depthEncoder.shader && metadata.depthEncodeRG && metadata.depthEncodeBA) SampleDepthEncoder(device);
        if (!replayCapture.requested) {
            SampleMaterialSamplers(device, metadata);
            SampleLocalLight(device, metadata);
        }
    }
    ReleaseSRWLockExclusive(&captureLock);
}

template <std::size_t N>
void DescribeDraw(IDirect3DDevice9* device, std::uint64_t shader, std::array<std::uint64_t, N>& logged, const char* stage,
    bool screenSpace = false);

// The sub-pixel shift of FSR's camera jitter on one scene draw, see its constructor
class JitterDraw {
public:
    explicit JitterDraw(IDirect3DDevice9* device);
    ~JitterDraw();
    JitterDraw(const JitterDraw&) = delete;
    JitterDraw& operator=(const JitterDraw&) = delete;

private:
    IDirect3DDevice9* device_ = nullptr;
    int register_ = 0;
    bool fixedFunction_ = false;
    float saved_[4][4]{};
    D3DMATRIX projection_{};
    IDirect3DVertexShader9* shader_ = nullptr; // the game's shader while its shifting copy draws
    DWORD constant_ = 0;
    float savedConstant_[4]{};

    bool Patch(IDirect3DDevice9* device, IDirect3DVertexShader9* shader, std::uint64_t hash);

    static void Unjittered(IDirect3DDevice9* device, std::uint64_t shader, bool screenSpace = false);
    static void AfterCopy(IDirect3DDevice9* device);
};

class CloudDraw {
public:
    explicit CloudDraw(IDirect3DDevice9* device);
    bool Skipped() const { return skip_; }

private:
    volumetric_clouds::Binding binding_;
    bool skip_ = false;
};

class ContactDraw {
public:
    explicit ContactDraw(IDirect3DDevice9* device);

private:
    contact_shadows::Binding binding_{original};
};

// The motion copy of a depth-pass draw, see object_motion.hpp. Any other draw takes the motion target away first.
class MotionDraw {
public:
    MotionDraw(IDirect3DDevice9* device, std::uint64_t call);
    bool Applied() const { return applied_; }
    MotionDraw(const MotionDraw&) = delete;
    MotionDraw& operator=(const MotionDraw&) = delete;
    ~MotionDraw()
    {
        if (!shader_) return;
        IDirect3DDevice9_SetPixelShader(device_, shader_);
        IDirect3DDevice9_SetPixelShaderConstantF(device_, object_motion::FirstConstant, saved_[0].data(), object_motion::ConstantCount);
    }

private:
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DPixelShader9* shader_ = nullptr;
    object_motion::Constants saved_{};
    bool applied_ = false;

    bool Apply(IDirect3DDevice9* device, std::uint64_t call);
};

class GBufferDraw {
public:
    GBufferDraw(IDirect3DDevice9* device, bool motionApplied);
    GBufferDraw(const GBufferDraw&) = delete;
    GBufferDraw& operator=(const GBufferDraw&) = delete;
    ~GBufferDraw()
    {
        if (shader_) IDirect3DDevice9_SetPixelShader(device_, shader_);
    }

private:
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DPixelShader9* shader_ = nullptr;
    bool Apply(IDirect3DDevice9* device);
};

// FusionFix's detail textures on the scene's materials, see detail_texture.hpp
// FEAR binds a white specular map with full alpha to materials without their own (a cardboard box); Sikkmod's
// roughness falls with the map's level, so it drew the box near a mirror: its environment map and highlights. While
// such a draw runs its specular sampler gets the default material instead (0.2, gloss 0.15, as gbuffer.hpp writes for
// a shader without a specular map), for Sikkmod as for our G-buffer. [Lighting] MatteSpecularPlaceholder
class SpecularPlaceholderDraw {
public:
    explicit SpecularPlaceholderDraw(IDirect3DDevice9* device);
    SpecularPlaceholderDraw(const SpecularPlaceholderDraw&) = delete;
    SpecularPlaceholderDraw& operator=(const SpecularPlaceholderDraw&) = delete;
    ~SpecularPlaceholderDraw()
    {
        if (!device_) return;
        original.SetTexture(device_, slot_, saved_);
        if (saved_) IDirect3DBaseTexture9_Release(saved_);
    }

private:
    IDirect3DDevice9* device_ = nullptr;
    DWORD slot_ = 0;
    IDirect3DBaseTexture9* saved_ = nullptr;
};

class DetailDraw {
public:
    explicit DetailDraw(IDirect3DDevice9* device);
    DetailDraw(const DetailDraw&) = delete;
    DetailDraw& operator=(const DetailDraw&) = delete;
    ~DetailDraw()
    {
        if (!shader_) return;
        IDirect3DDevice9_SetPixelShader(device_, shader_);
        for (std::size_t i = 0; i < constants_.size(); ++i)
            IDirect3DDevice9_SetPixelShaderConstantF(device_, constants_[i], &savedConstants_[4 * i], 1);
        original.SetTexture(device_, slot_, texture_);
        if (texture_) IDirect3DBaseTexture9_Release(texture_);
        for (std::size_t i = 0; i < States.size(); ++i) IDirect3DDevice9_SetSamplerState(device_, slot_, States[i], saved_[i]);
    }

    static constexpr std::array<D3DSAMPLERSTATETYPE, 8> States = {D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MAGFILTER,
        D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_MAXANISOTROPY, D3DSAMP_SRGBTEXTURE, D3DSAMP_MIPMAPLODBIAS};

private:
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DPixelShader9* shader_ = nullptr;
    IDirect3DBaseTexture9* texture_ = nullptr;
    DWORD slot_ = 0;
    std::array<DWORD, 4> constants_{};
    std::array<DWORD, States.size()> saved_{};
    std::array<float, 16> savedConstants_{};
};

// The share of the grain's relief a material keeps (DetailStrength sets it): none where it has a visible highlight
float detailRelief = 1.0f;

// What DetailStrength found for the current draw, for detail-pick
struct DetailTrace {
    bool valid = false;
    std::uint64_t shader = 0;
    UINT diffuseWidth = 0, diffuseHeight = 0;
    float colour = -1, bumps = -1, gloss = -1, shine = -1, strength = 0, relief = 0;
};
DetailTrace detailTrace;
// Through a scope the narrow view magnifies distant walls as if close up, and their grain reads as noise: the grain
// fades out between a vertical field of view of 50 and 35 degrees (FEAR's normal view is 70), from the last frame's camera
float detailZoomFade = 1.0f;

// How much grain the material of a draw takes, from its diffuse and normal maps (detail_texture::Score): concrete and
// plaster all of it, paint, metal and tiles little or none. A texture that cannot be read, such as the scope's view
// the game renders into a target, gets none.
float DetailStrength(IDirect3DDevice9* device, const shader_bytecode::Metadata& metadata)
{
    const auto score = [&](int slot, bool normal) -> float {
        if (slot < 0) return -1.0f;
        IDirect3DBaseTexture9* texture = nullptr;
        if (FAILED(IDirect3DDevice9_GetTexture(device, slot, &texture)) || !texture) return -1.0f;
        bool fresh = false;
        const auto* measured = detailScores.Get(texture, fresh);
        float value = -1.0f;
        if (measured && measured->readable) {
            const auto& s = detailSettings;
            value = normal ? detail_texture::Smoothstep(s.bumpsLow, s.bumpsHigh, measured->bumps)
                           : detail_texture::Smoothstep(s.colourLow, s.colourHigh, measured->colour);
        }
        if (fresh && detailScoresLogged < 64) {
            ++detailScoresLogged;
            D3DSURFACE_DESC desc{};
            if (IDirect3DBaseTexture9_GetType(texture) == D3DRTYPE_TEXTURE)
                IDirect3DTexture9_GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(texture), 0, &desc);
            Log("status stage=detail-texture-score map=%s size=%ux%u format=0x%08X readable=%d colour=%.4f bumps=%.4f grain=%.2f",
                normal ? "normal" : "diffuse", desc.Width, desc.Height, unsigned(desc.Format), measured->readable,
                measured->colour, measured->bumps, value);
        }
        IDirect3DBaseTexture9_Release(texture);
        return value;
    };
    const float colour = score(metadata.diffuseSampler, false), bumps = score(metadata.normalSampler, true);
    detailTrace = {};
    detailTrace.valid = true;
    detailTrace.shader = metadata.hash;
    detailTrace.colour = colour;
    detailTrace.bumps = bumps;
    // A diffuse map not read yet or unreadable (the scope's view through its lens): none, whatever the normal map;
    // any readable surface keeps the floor
    if (colour < 0.0f) return 0.0f;
    // The grain adds the fine detail a material's own textures lack. Picked in game: a concrete wall has a soft diffuse
    // map and a flat normal map (scores 0.14 and 0.03), a painted metal cabinet a mottled diffuse map and a dented
    // normal map (1 and 1), with the same specular gloss and light. So the more detail its own maps have, the less
    // grain a material takes, down to the detailed share; relief alike.
    const float detailed = std::max({colour, bumps, 0.0f});
    float strength = 1.0f - detailed * (1.0f - detailSettings.detailedKeep);
    detailRelief = 1.0f;
    // A shiny material (plastic, paint, metal) keeps only a little: its specular map's gloss or level is high
    if (metadata.specularSampler >= 0) {
        IDirect3DBaseTexture9* texture = nullptr;
        if (SUCCEEDED(IDirect3DDevice9_GetTexture(device, metadata.specularSampler, &texture)) && texture) {
            bool fresh = false;
            if (const auto* measured = detailScores.Get(texture, fresh); measured && measured->readable) {
                const auto& s = detailSettings;
                const float shiny = std::max(detail_texture::Smoothstep(s.glossLow, s.glossHigh, measured->gloss) *
                        detail_texture::Smoothstep(s.levelLow, s.levelHigh, measured->shine),
                    detail_texture::Smoothstep(s.shineLow, s.shineHigh, measured->shine));
                strength *= 1.0f - shiny * (1.0f - detailSettings.shiny);
                detailTrace.gloss = measured->gloss;
                detailTrace.shine = measured->shine;
                detailRelief = 1.0f - detail_texture::Smoothstep(s.reliefLow, s.reliefHigh, measured->shine);
                if (fresh && detailScoresLogged < 64) {
                    ++detailScoresLogged;
                    Log("status stage=detail-texture-score map=specular gloss=%.4f shine=%.4f shiny=%.2f", measured->gloss,
                        measured->shine, shiny);
                }
            }
            IDirect3DBaseTexture9_Release(texture);
        }
    }
    detailRelief = std::max(detailRelief, detailSettings.reliefMin);
    detailTrace.strength = strength;
    detailTrace.relief = detailRelief;
    return strength;
}

// Sikkmod's GTAO, SSR and shadow-blur noise moved every frame while FSR accumulates frames, see temporal_noise.hpp
class NoiseDraw {
public:
    explicit NoiseDraw(IDirect3DDevice9* device);
    NoiseDraw(const NoiseDraw&) = delete;
    NoiseDraw& operator=(const NoiseDraw&) = delete;
    ~NoiseDraw()
    {
        if (!shader_) return;
        IDirect3DDevice9_SetPixelShader(device_, shader_);
        IDirect3DDevice9_SetPixelShaderConstantF(device_, constant_, saved_, 1);
    }

private:
    IDirect3DDevice9* device_ = nullptr;
    IDirect3DPixelShader9* shader_ = nullptr;
    DWORD constant_ = 0;
    float saved_[4]{};
};

class ReflectionDraw {
public:
    explicit ReflectionDraw(IDirect3DDevice9* device);
    ReflectionDraw(const ReflectionDraw&) = delete;
    ReflectionDraw& operator=(const ReflectionDraw&) = delete;
    ~ReflectionDraw()
    {
        if (!scene_) return;
        original.SetTexture(device_, slot_, scene_);
        IDirect3DBaseTexture9_Release(scene_);
    }

private:
    IDirect3DDevice9* device_ = nullptr;
    DWORD slot_ = 0;
    IDirect3DBaseTexture9* scene_ = nullptr;
};

void LiveBeforeDraw(IDirect3DDevice9* device);

// detail-pick: for one frame, every opaque scene draw the detail textures looked at is drawn again into the 3x3
// pixels at the centre of the screen with an occlusion query, depth equal and no writes; the draws seen there are
// logged with what the detail textures found for them
struct PickEntry {
    IDirect3DQuery9* query = nullptr;
    DetailTrace trace;
    DWORD blend = 0, source = 0, destination = 0;
};
std::vector<PickEntry> pickEntries;
bool pickFrame = false;
bool SceneSize(UINT& width, UINT& height);

template <typename Redraw>
void Pick(IDirect3DDevice9* device, Redraw redraw)
{
    UINT width = 0, height = 0;
    if (!pickFrame || !detailTrace.valid || pickEntries.size() >= 512 || !SceneSize(width, height)) return;
    // Every pass of a surface: the ambient pass, the lights and any blended layers (decals, dirt) over it
    DWORD blend = 0, source = 0, destination = 0;
    IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend);
    IDirect3DDevice9_GetRenderState(device, D3DRS_SRCBLEND, &source);
    IDirect3DDevice9_GetRenderState(device, D3DRS_DESTBLEND, &destination);
    IDirect3DQuery9* query = nullptr;
    if (FAILED(IDirect3DDevice9_CreateQuery(device, D3DQUERYTYPE_OCCLUSION, &query)) || !query) return;
    constexpr D3DRENDERSTATETYPE States[] = {D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1, D3DRS_COLORWRITEENABLE2,
        D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE};
    constexpr DWORD Values[] = {0, 0, 0, FALSE, D3DCMP_EQUAL, FALSE, TRUE};
    DWORD saved[std::size(States)]{};
    for (std::size_t i = 0; i < std::size(States); ++i) {
        IDirect3DDevice9_GetRenderState(device, States[i], &saved[i]);
        IDirect3DDevice9_SetRenderState(device, States[i], Values[i]);
    }
    RECT scissor{}, centre{LONG(width / 2 - 1), LONG(height / 2 - 1), LONG(width / 2 + 2), LONG(height / 2 + 2)};
    IDirect3DDevice9_GetScissorRect(device, &scissor);
    IDirect3DDevice9_SetScissorRect(device, &centre);
    IDirect3DQuery9_Issue(query, D3DISSUE_BEGIN);
    redraw();
    IDirect3DQuery9_Issue(query, D3DISSUE_END);
    IDirect3DDevice9_SetScissorRect(device, &scissor);
    for (std::size_t i = 0; i < std::size(States); ++i) IDirect3DDevice9_SetRenderState(device, States[i], saved[i]);
    pickEntries.push_back({query, detailTrace, blend, source, destination});
}

void FinishPick()
{
    if (!pickFrame) return;
    pickFrame = false;
    unsigned seen = 0;
    for (auto& entry : pickEntries) {
        DWORD pixels = 0;
        for (unsigned tries = 0; tries < 2000; ++tries) {
            const HRESULT result = IDirect3DQuery9_GetData(entry.query, &pixels, sizeof(pixels), D3DGETDATA_FLUSH);
            if (result != S_FALSE) break;
            Sleep(0);
        }
        if (pixels) {
            ++seen;
            const auto& t = entry.trace;
            Log("status stage=detail-pick pixels=%lu blend=%lu:%lu:%lu shader=0x%016llX colour=%.4f lean=%.4f gloss=%.4f light=%.4f "
                "strength=%.3f relief=%.3f", static_cast<unsigned long>(pixels), static_cast<unsigned long>(entry.blend),
                static_cast<unsigned long>(entry.source), static_cast<unsigned long>(entry.destination),
                static_cast<unsigned long long>(t.shader), t.colour, t.bumps, t.gloss, t.shine, t.strength, t.relief);
        }
        IDirect3DQuery9_Release(entry.query);
    }
    Log("status stage=detail-pick-done draws=%u seen=%u", unsigned(pickEntries.size()), seen);
    pickEntries.clear();
}

void RtSceneDraw(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT vertices, UINT start,
    UINT count);
void RtSceneEndFrame();
void RtSceneSampleDraw(IDirect3DDevice9* device, UINT count);
HANDLE RtSceneMapping();
void RtWritePayload();
void CaptureAmbientOnly(IDirect3DDevice9* device);
void PropDepthStep(IDirect3DDevice9* device);
void PollLightScan();
std::uint32_t ReadRtTexture(IDirect3DDevice9* device, DWORD sampler);

void GatherRtParticles(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base, UINT startVertexOrIndex,
    UINT primCount, bool indexed, const void* upVertices = nullptr, UINT upStride = 0);

HRESULT WINAPI ObserveDrawPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT start, UINT count)
{
    LiveBeforeDraw(device);
    ProbeDraw(device);
    CaptureAmbientOnly(device);
    RtSceneSampleDraw(device, count);
    GatherRtParticles(device, type, 0, start, count, false);
    const MotionDraw motionDraw(device, (std::uint64_t(type) << 56) ^ (std::uint64_t(start) << 24) ^ count);
    const JitterDraw jitter(device);
    const HudDraw hud(device);
    const material_filtering::Draw filtering(device, ActiveMaterialSamplers(device), MaterialAnisotropy(device),
        TextureSamplers(device), TextureLodBias());
    const ReflectionDraw reflection(device);
    const SpecularPlaceholderDraw placeholder(device);
    const DetailDraw detail(device);
    const GBufferDraw gbufferDraw(device, motionDraw.Applied());
    const ContactDraw contact(device);
    const NoiseDraw noise(device);
    const CloudDraw clouds(device);
    if (clouds.Skipped()) return S_OK;
    const HRESULT drawn = original.DrawPrimitive(device, type, start, count);
    Pick(device, [&] { original.DrawPrimitive(device, type, start, count); });
    return drawn;
}

HRESULT WINAPI ObserveDrawIndexedPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base,
    UINT minIndex, UINT vertices, UINT start, UINT count)
{
    LiveBeforeDraw(device);
    ProbeDraw(device);
    CaptureAmbientOnly(device);
    // Before MotionDraw puts its own copy of the depth pass's pixel shader in, and before JitterDraw shifts mObjectToClip
    RtSceneDraw(device, type, base, minIndex, vertices, start, count);
    GatherRtParticles(device, type, base, start, count, true);
    const MotionDraw motionDraw(device, (std::uint64_t(type) << 56) ^ (std::uint64_t(std::uint32_t(base)) << 40) ^ (std::uint64_t(minIndex) << 28) ^ (std::uint64_t(vertices) << 16) ^ (std::uint64_t(start) * 0x10001) ^ (std::uint64_t(count) << 4) ^ 1);
    const JitterDraw jitter(device);
    const HudDraw hud(device);
    const material_filtering::Draw filtering(device, ActiveMaterialSamplers(device), MaterialAnisotropy(device),
        TextureSamplers(device), TextureLodBias());
    const ReflectionDraw reflection(device);
    const SpecularPlaceholderDraw placeholder(device);
    const DetailDraw detail(device);
    const GBufferDraw gbufferDraw(device, motionDraw.Applied());
    const ContactDraw contact(device);
    const NoiseDraw noise(device);
    const CloudDraw clouds(device);
    if (clouds.Skipped()) return S_OK;
    const HRESULT drawn = original.DrawIndexedPrimitive(device, type, base, minIndex, vertices, start, count);
    Pick(device, [&] { original.DrawIndexedPrimitive(device, type, base, minIndex, vertices, start, count); });
    return drawn;
}

HRESULT WINAPI ObserveDrawPrimitiveUP(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT count,
    const void* vertices, UINT stride)
{
    LiveBeforeDraw(device);
    ProbeDraw(device);
    CaptureAmbientOnly(device);
    GatherRtParticles(device, type, 0, 0, count, false, vertices, stride);
    const MotionDraw motionDraw(device, 0);
    const JitterDraw jitter(device);
    const HudDraw hud(device);
    const material_filtering::Draw filtering(device, ActiveMaterialSamplers(device), MaterialAnisotropy(device),
        TextureSamplers(device), TextureLodBias());
    const ReflectionDraw reflection(device);
    const SpecularPlaceholderDraw placeholder(device);
    const DetailDraw detail(device);
    const GBufferDraw gbufferDraw(device, motionDraw.Applied());
    const ContactDraw contact(device);
    const NoiseDraw noise(device);
    const CloudDraw clouds(device);
    if (clouds.Skipped()) return S_OK;
    const HRESULT drawn = original.DrawPrimitiveUP(device, type, count, vertices, stride);
    Pick(device, [&] { original.DrawPrimitiveUP(device, type, count, vertices, stride); });
    return drawn;
}

HRESULT WINAPI ObserveDrawIndexedPrimitiveUP(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT minIndex,
    UINT vertices, UINT count, const void* indices, D3DFORMAT format, const void* data, UINT stride)
{
    LiveBeforeDraw(device);
    ProbeDraw(device);
    CaptureAmbientOnly(device);
    const MotionDraw motionDraw(device, 0);
    const JitterDraw jitter(device);
    const HudDraw hud(device);
    const material_filtering::Draw filtering(device, ActiveMaterialSamplers(device), MaterialAnisotropy(device),
        TextureSamplers(device), TextureLodBias());
    const ReflectionDraw reflection(device);
    const SpecularPlaceholderDraw placeholder(device);
    const DetailDraw detail(device);
    const GBufferDraw gbufferDraw(device, motionDraw.Applied());
    const ContactDraw contact(device);
    const NoiseDraw noise(device);
    const CloudDraw clouds(device);
    if (clouds.Skipped()) return S_OK;
    const HRESULT drawn = original.DrawIndexedPrimitiveUP(device, type, minIndex, vertices, count, indices, format, data, stride);
    Pick(device, [&] { original.DrawIndexedPrimitiveUP(device, type, minIndex, vertices, count, indices, format, data, stride); });
    return drawn;
}

void BeginFrame(IDirect3DDevice9* device)
{
    eventCount = 0;
    droppedEvents = 0;
    materialSampleCount = 0;
    lightSampleCount = 0;
    capturedAnisotropy = anisotropy;
    capturedDevice = device;
    capturing.store(true, std::memory_order_relaxed);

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

void StartCapture(IDirect3DDevice9* device, const char* source)
{
    ++captureId;
    Log("status stage=capture-start id=%u source=%s", captureId, source);
    BeginFrame(device);
}

void ReleaseFrame(bool clearShaderCache = true)
{
    capturing.store(false, std::memory_order_relaxed);
    capturedDevice = nullptr;
    surface_dump::Release(depthSample.snapshot);
    surface_dump::Release(sceneCopy);
    depthSample = {};
    geometryTransforms = {};
    cameraCensus = {};
    depthEncoder = {};
    captureBackBuffer = nullptr;
    backBufferWidth = backBufferHeight = 0;
    if (!clearShaderCache) return;
    for (auto& entry : shaderCache) {
        if (entry.shader) IDirect3DPixelShader9_Release(entry.shader);
        entry = {};
    }
    nextShader = 0;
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
    for (unsigned i = 0; i < materialSampleCount; ++i) {
        const auto& sample = materialSamples[i];
        Log("material-sampler shader=0x%016llX slot=%u min=%lu mip=%lu max_anisotropy=%lu requested=%lu",
            static_cast<unsigned long long>(sample.shader), sample.slot, static_cast<unsigned long>(sample.sampler.minFilter),
            static_cast<unsigned long>(sample.sampler.mipFilter), static_cast<unsigned long>(sample.sampler.maxAnisotropy),
            static_cast<unsigned long>(capturedAnisotropy));
    }
    for (unsigned i = 0; i < lightSampleCount; ++i) {
        const auto& sample = lightSamples[i];
        Log("local-light vertex_shader=0x%016llX pixel_shader=0x%016llX world=%.3f,%.3f,%.3f radius=%.3f "
            "screen=%.2f,%.2f clip_w=%.3f depth_ready=%d scene_copied=%d src_blend=%lu dst_blend=%lu stencil=%lu",
            static_cast<unsigned long long>(sample.vertexShader), static_cast<unsigned long long>(sample.pixelShader),
            sample.position[0], sample.position[1], sample.position[2], sample.radius, sample.screen[0], sample.screen[1],
            sample.clipW, sample.depthReady, sample.afterSceneCopy, static_cast<unsigned long>(sample.srcBlend),
            static_cast<unsigned long>(sample.dstBlend), static_cast<unsigned long>(sample.stencil));
    }
    for (unsigned i = 0; i < cameraCensus.count; ++i) {
        const auto& camera = cameraCensus.candidates[i];
        Log("camera-candidate vertex_shader=0x%016llX eye=%.2f,%.2f,%.2f near=%.4g far=%.6g fov_deg=%.3f first_draw=%u "
            "draws=%u depth_write_draws=%u probe=%d",
            static_cast<unsigned long long>(camera.vertexShader), camera.eye[0], camera.eye[1], camera.eye[2], camera.nearPlane,
            camera.farPlane, camera.verticalFov * 57.29577951308232, camera.firstDraw, camera.draws, camera.depthWriteDraws,
            int(camera.probe));
    }
    Log("camera-census draws=%u cameras=%u unsupported=%u", cameraCensus.draws, cameraCensus.count, cameraCensus.failed);
    unsigned artifacts = 0;
    if (SaveSnapshot(depthSample.snapshot, live_server::Depth)) artifacts |= live_server::Depth.bit;
    if (SaveSnapshot(sceneCopy, live_server::SceneCopy)) artifacts |= live_server::SceneCopy.bit;
    if (SaveSnapshot(finalColor, live_server::Final)) artifacts |= live_server::Final.bit;
    Log("capture-end id=%u events=%u dropped=%u", captureId, eventCount, droppedEvents);

    ReleaseFrame();
    live_server::PublishCapture(captureId, artifacts);
}

struct ReplayJob {
    unsigned id;
    unsigned width;
    unsigned height;
    HANDLE mapping;
    wchar_t executable[MAX_PATH];
    wchar_t output[MAX_PATH];
};

DWORD WINAPI RunReplay(void* state)
{
    auto* job = static_cast<ReplayJob*>(state);
    const fsr_live::Handle mapping(job->mapping);
    DWORD error = 0, exitCode = 0;
    const auto* failure = fsr_live::RunHelper(job->executable, job->output, mapping.Get(), logFile, error, exitCode);
    if (!failure && GetFileAttributesW(job->output) == INVALID_FILE_ATTRIBUTES) failure = "output-missing";
    Log("capture-begin id=%u boundary=fsr-live", job->id);
    if (failure) {
        Log("error stage=fsr-live id=%u reason=%s win32=%lu exit=%lu", job->id, failure,
            static_cast<unsigned long>(error), static_cast<unsigned long>(exitCode));
        DeleteFileW(job->output);
    } else {
        Log("snapshot role=upscaled width=%u height=%u format=0x00000016 file=FEAR.RenderDiagnostics.capture-%u-%u-upscaled.bmp",
            job->width, job->height, unsigned(GetCurrentProcessId()), job->id);
        Log("status stage=fsr-live-ready id=%u width=%u height=%u", job->id, job->width, job->height);
    }
    Log("capture-end id=%u events=0 dropped=0", job->id);
    const unsigned id = job->id;
    delete job;
    live_server::PublishCapture(id, failure ? 0 : live_server::Upscaled.bit);
    return 0;
}

void FailReplay(const char* reason, HRESULT result = S_OK)
{
    Log("capture-begin id=%u boundary=fsr-live", captureId);
    Log("error stage=fsr-live id=%u frames=%u reason=%s hresult=0x%08X", captureId, replayCapture.frames,
        reason, unsigned(result));
    Log("capture-end id=%u events=0 dropped=0", captureId);
    ReleaseFrame();
    if (replayCapture.input) UnmapViewOfFile(replayCapture.input);
    if (replayCapture.mapping) CloseHandle(replayCapture.mapping);
    replayCapture = {};
    live_server::PublishCapture(captureId, 0);
}

void StartReplay(IDirect3DDevice9* device, const char* source)
{
    ++captureId;
    wchar_t helper[MAX_PATH];
    if (!SiblingPath(pluginModule, FsrReplayExecutable, helper) || GetFileAttributesW(helper) == INVALID_FILE_ATTRIBUTES) {
        FailReplay("helper-missing");
        return;
    }
    replayCapture.requested = true;
    Log("status stage=fsr-live-start id=%u source=%s", captureId, source);
    BeginFrame(device);
}

void FinishReplayFrame(IDirect3DDevice9* device)
{
    if (device != capturedDevice) return FailReplay("device-changed");
    if (!sceneCopy.queued || FAILED(sceneCopy.result)) return FailReplay("scene-copy", sceneCopy.result);
    if (depthSample.shader.hash != shader_bytecode::SikkmodShadowBlur || depthSample.srgb != 0 ||
        !depthSample.hasClipDepthScale || !std::isfinite(depthSample.clipDepthScale[0]) || depthSample.clipDepthScale[0] <= 0 ||
        FAILED(depthSample.snapshot.result)) return FailReplay("packed-depth", depthSample.snapshot.result);
    if (!geometryTransforms.recorded) return FailReplay("camera-constants");

    const UINT width = sceneCopy.desc.Width;
    const UINT height = sceneCopy.desc.Height;
    if (!fsr_live::ValidSize(width, height) || depthSample.snapshot.desc.Width != width || depthSample.snapshot.desc.Height != height ||
        (replayCapture.input && (replayCapture.input->width != width || replayCapture.input->height != height))) {
        return FailReplay("input-size");
    }
    LARGE_INTEGER tick{};
    QueryPerformanceCounter(&tick);
    if (!replayCapture.input) {
        fsr_live::Input header{};
        header.magic = fsr_live::Magic;
        header.width = width;
        header.height = height;
        header.frameTime = 1000.0f / 60;
        const auto size = static_cast<DWORD>(fsr_live::MappingBytes(header));
        replayCapture.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, size, nullptr);
        if (!replayCapture.mapping) return FailReplay("create-mapping", HRESULT_FROM_WIN32(GetLastError()));
        auto* view = MapViewOfFile(replayCapture.mapping, FILE_MAP_WRITE, 0, 0, size);
        if (!view) return FailReplay("map-input", HRESULT_FROM_WIN32(GetLastError()));
        replayCapture.input = new (view) fsr_live::Input(header);
        replayCapture.firstFrame = tick;
    }
    auto* input = replayCapture.input;
    auto& camera = input->camera[replayCapture.frames];
    std::memcpy(camera.objectToClip, geometryTransforms.objectToClip, sizeof(camera.objectToClip));
    std::memcpy(camera.objectToWorld, geometryTransforms.objectToWorld, sizeof(camera.objectToWorld));
    camera.clipDepthScale = depthSample.clipDepthScale[0];
    auto* pixels = reinterpret_cast<std::byte*>(input) + sizeof(*input) + fsr_live::FrameOffset(*input, replayCapture.frames);
    HRESULT result = surface_dump::CopyPixels(sceneCopy, pixels);
    if (SUCCEEDED(result)) result = surface_dump::CopyPixels(depthSample.snapshot, pixels + fsr_live::ImageBytes(*input));
    if (FAILED(result)) return FailReplay("copy-input", result);
    ++replayCapture.frames;
    Log("status stage=fsr-live-frame id=%u frame=%u width=%u height=%u", captureId, replayCapture.frames,
        unsigned(width), unsigned(height));
    if (replayCapture.frames < fsr_live::FrameCount) {
        ReleaseFrame(false);
        BeginFrame(device);
        return;
    }

    LARGE_INTEGER frequency{};
    if (QueryPerformanceFrequency(&frequency)) {
        const auto ms = double(tick.QuadPart - replayCapture.firstFrame.QuadPart) * 1000 / double(frequency.QuadPart);
        if (ms > 0 && ms <= 250) input->frameTime = static_cast<float>(ms);
    }
    auto* job = new (std::nothrow) ReplayJob{captureId, fsr_live::QualityExtent(width), fsr_live::QualityExtent(height),
        replayCapture.mapping, {}, {}};
    if (!job) return FailReplay("allocate-helper-job");
    if (!SiblingPath(pluginModule, FsrReplayExecutable, job->executable) ||
        !live_server::SnapshotPath(pluginModule, captureId, live_server::Upscaled, job->output)) {
        delete job;
        return FailReplay("helper-path");
    }
    UnmapViewOfFile(input);
    replayCapture.input = nullptr;
    ReleaseFrame();
    Log("status stage=fsr-live-dispatch id=%u", captureId);
    const fsr_live::Handle worker(CreateThread(nullptr, 0, RunReplay, job, 0, nullptr));
    if (!worker) {
        const DWORD error = GetLastError();
        delete job;
        return FailReplay("launch-worker", HRESULT_FROM_WIN32(error));
    }
    replayCapture = {};
}


// ---------------------------------------------------------------------------------------------
// FSR on every frame (fsr_link.hpp): the scene and Sikkmod's packed depth at the end of the scene, before the
// HUD, go to FEAR.FsrReplay.exe --serve, and its output replaces the scene in the back buffer.

struct ShaderEntry {
    const void* shader = nullptr; // holds a reference, so the address is never reused for another shader
    shader_bytecode::Metadata metadata;
};

std::array<ShaderEntry, 4096> shaderTable;
unsigned shaderTableCount = 0;
IDirect3DDevice9* shaderTableDevice = nullptr;

// The references would keep a device the game replaced alive
void ClearShaderTable()
{
    for (auto& entry : shaderTable) {
        if (entry.shader) static_cast<IUnknown*>(const_cast<void*>(entry.shader))->lpVtbl->Release(
            static_cast<IUnknown*>(const_cast<void*>(entry.shader)));
        entry = {};
    }
    shaderTableCount = 0;
}

// Metadata of a shader returned by Get*Shader, whose reference this takes
template <typename Shader>
const shader_bytecode::Metadata& LookupShader(Shader* shader)
{
    const auto key = reinterpret_cast<std::uintptr_t>(shader);
    std::size_t index = (key >> 4) * 2654435761u % shaderTable.size();
    for (;; index = (index + 1) % shaderTable.size()) {
        auto& entry = shaderTable[index];
        if (entry.shader == shader) {
            shader->lpVtbl->Release(shader);
            return entry.metadata;
        }
        if (entry.shader) continue;
        if (shaderTableCount < shaderTable.size() * 3 / 4) {
            entry = {shader, GetBytecode(shader)};
            ++shaderTableCount;
            return entry.metadata;
        }
        static shader_bytecode::Metadata uncached;
        uncached = GetBytecode(shader);
        shader->lpVtbl->Release(shader);
        return uncached;
    }
}

void UseShaderTable(IDirect3DDevice9* device)
{
    if (device == shaderTableDevice) return;
    ClearShaderTable();
    shaderTableDevice = device;
}

std::uint16_t ActiveMaterialSamplers(IDirect3DDevice9* device)
{
    if (anisotropy <= 1) return 0;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return 0;
    UseShaderTable(device);
    return LookupShader(shader).materialSamplers;
}

// The material textures of the scene's draws, for the mip bias while FSR accumulates frames
std::uint16_t TextureSamplers(IDirect3DDevice9* device)
{
    if (TextureLodBias() >= 0.0f) return 0;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return 0;
    UseShaderTable(device);
    return LookupShader(shader).textureSamplers;
}

struct LocalLightTransforms {
    fsr_live::CameraConstants matrices{};
    std::array<float, 3> world{};
    std::array<float, 4> clip{};
    std::uint64_t vertexShader = 0;
    int spotProjection = -1, cubeProjection = -1, spotNear = -1;
};

bool ReadLocalLightTransforms(IDirect3DDevice9* device, LocalLightTransforms& light)
{
    IDirect3DVertexShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &shader)) || !shader) return false;
    UseShaderTable(device);
    const auto& vertex = LookupShader(shader);
    if (vertex.objectSpaceLight < 0 || vertex.objectToWorld < 0 || vertex.objectToClip < 0) return false;

    float local[4]{};
    auto& matrices = light.matrices;
    if (FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertex.objectSpaceLight, local, 1)) ||
        FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertex.objectToWorld, &matrices.objectToWorld[0][0], 3)) ||
        FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertex.objectToClip, &matrices.objectToClip[0][0], 4))) return false;

    const auto transform = [&](const float (&row)[4]) {
        return row[0] * local[0] + row[1] * local[1] + row[2] * local[2] + row[3];
    };
    for (std::size_t i = 0; i < light.world.size(); ++i) {
        light.world[i] = transform(matrices.objectToWorld[i]);
        if (!std::isfinite(light.world[i])) return false;
    }
    for (std::size_t i = 0; i < light.clip.size(); ++i) {
        light.clip[i] = transform(matrices.objectToClip[i]);
        if (!std::isfinite(light.clip[i])) return false;
    }
    light.vertexShader = vertex.hash;
    light.spotProjection = vertex.spotProjection;
    light.cubeProjection = vertex.cubeProjection;
    light.spotNear = vertex.spotNear;
    return true;
}

void SampleLocalLight(IDirect3DDevice9* device, const shader_bytecode::Metadata& pixel)
{
    if (pixel.inverseLightRadius < 0 || !captureBackBuffer || lightSampleCount == lightSamples.size()) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool mainScene = target == captureBackBuffer;
    IDirect3DSurface9_Release(target);
    if (!mainScene) return;

    LocalLightTransforms light;
    float inverseRadius[4]{};
    if (!ReadLocalLightTransforms(device, light) || !ReadShaderConstant(device, pixel.inverseLightRadius, inverseRadius) ||
        !std::isfinite(inverseRadius[0]) || inverseRadius[0] <= 0) return;

    LightSample sample{};
    sample.pixelShader = pixel.hash;
    sample.vertexShader = light.vertexShader;
    std::copy(light.world.begin(), light.world.end(), sample.position);
    sample.radius = 1.0f / inverseRadius[0];
    if (!std::isfinite(sample.radius)) return;
    sample.clipW = light.clip[3];
    if (sample.clipW > 0) {
        sample.screen[0] = (0.5f + 0.5f * light.clip[0] / sample.clipW) * backBufferWidth;
        sample.screen[1] = (0.5f - 0.5f * light.clip[1] / sample.clipW) * backBufferHeight;
    }
    sample.depthReady = depthSample.shader.hash == shader_bytecode::SikkmodShadowBlur && depthSample.hasClipDepthScale;
    sample.afterSceneCopy = sceneCopy.queued;
    const auto end = lightSamples.begin() + lightSampleCount;
    if (std::any_of(lightSamples.begin(), end, [&](const LightSample& previous) {
        return previous.pixelShader == sample.pixelShader && previous.vertexShader == sample.vertexShader &&
            previous.depthReady == sample.depthReady && previous.afterSceneCopy == sample.afterSceneCopy &&
            std::abs(previous.position[0] - sample.position[0]) < 0.5f &&
            std::abs(previous.position[1] - sample.position[1]) < 0.5f &&
            std::abs(previous.position[2] - sample.position[2]) < 0.5f;
    })) return;
    IDirect3DDevice9_GetRenderState(device, D3DRS_SRCBLEND, &sample.srcBlend);
    IDirect3DDevice9_GetRenderState(device, D3DRS_DESTBLEND, &sample.dstBlend);
    IDirect3DDevice9_GetRenderState(device, D3DRS_STENCILENABLE, &sample.stencil);
    lightSamples[lightSampleCount++] = sample;
}

struct LiveFsr {
    bool enabled = false;          // wanted: ini, Ctrl+Shift+F10 or the live bridge
    bool failed = false;           // gave up until the game restarts
    float sharpness = 0.0f;
    IDirect3DDevice9* device = nullptr;
    dxvk_bridge::Bridge* bridge = nullptr;
    fsr_client::Helper helper;
    bool helperStarted = false;
    std::uint64_t value = 0;       // last fence value submitted
    bool reset = true;
    LARGE_INTEGER lastEvaluate{};
    LARGE_INTEGER frequency{};

    // This frame
    IDirect3DSurface9* backBuffer = nullptr; // compared only, not referenced
    UINT width = 0;
    UINT height = 0;
    IDirect3DTexture9* packedDepth = nullptr;
    // Sikkmod's packed depth is only whole while its lights are drawn: by the end of the scene the texture can be
    // overwritten (all white in the game's corridors). A copy taken at the frame's first ShadowBlur draw is what the
    // scene-end passes (indirect light, FSR, effects) read; contact shadows run during the light passes and keep
    // the original.
    IDirect3DTexture9* sceneDepth = nullptr;
    IDirect3DSurface9* sceneDepthSurface = nullptr;
    bool sceneDepthFresh = false;  // copied this frame
    bool sceneDepthFailed = false;
    float clipDepthScale = 0.0f;
    fsr_live::CameraConstants camera{};
    bool cameraSeen = false;
    bool evaluated = false;
    bool wroteOutput = false;      // FSR's output goes into the back buffer this frame
    bool backBufferChecked = false;
    bool jitter = false;           // this frame's scene is shifted: FSR ran on the frame before
    float jitterPixels[2]{};       // how far, in render pixels, x right and y down
    float jitterNdc[2]{};
    unsigned jitterIndex = 0;
    bool previousWroteOutput = false;

    // Since the last statistics line
    unsigned frames = 0, evaluatedFrames = 0, noDepth = 0, noCamera = 0, noCopy = 0;
    bool sceneCopied = false;      // the game copied the scene; FSR runs at the first HUD draw after it
    unsigned jitteredDraws = 0, unjitteredDraws = 0, afterCopyDraws = 0;
    bool reportedDecalJitter = false;
    bool reportedVertexJitter = false;
    std::array<std::uint64_t, 8> unpatchedVertexShaders{}; // vertex shaders the position shift could not be added to
    std::array<std::uint64_t, 8> sceneEndShaders{};   // vertex shaders of the draws that ended the scene, logged once
    std::array<std::uint64_t, 32> unjitteredShaders{}; // shader pairs drawing the scene without the shift, logged once
    std::array<std::uint64_t, 8> afterCopyShaders{};  // vertex shaders of depth-tested draws after FSR's input, logged once
    double cpuMs = 0.0, cpuMaxMs = 0.0;
};

LiveFsr& live = *new LiveFsr; // never destroyed: the helper outlives nothing at exit, it watches the game process
contact_shadows::Constants contactConstants{};
fsr_live::Matrix contactViewProjection{};
bool contactConstantsReady = false;
IDirect3DTexture9* contactDepthFallback = nullptr;
float contactDepthFallbackScale = 0.0f;
bool contactReported = false;
bool contactBindingError = false;

void ReleaseLiveDepth()
{
    if (live.packedDepth) IDirect3DTexture9_Release(live.packedDepth);
    live.packedDepth = nullptr;
    if (live.sceneDepthSurface) IDirect3DSurface9_Release(live.sceneDepthSurface);
    if (live.sceneDepth) IDirect3DTexture9_Release(live.sceneDepth);
    live.sceneDepthSurface = nullptr;
    live.sceneDepth = nullptr;
    live.sceneDepthFresh = live.sceneDepthFailed = false;
    if (contactDepthFallback) IDirect3DTexture9_Release(contactDepthFallback);
    contactDepthFallback = nullptr;
    contactConstantsReady = false;
}

bool SceneSize(UINT& width, UINT& height)
{
    width = live.width;
    height = live.height;
    return width && height;
}

bool LiveActive()
{
    return live.enabled && !live.failed;
}

bool ScenePostProcessing()
{
    return LiveActive() || indirectLightEnabled || occlusionEnabled || screenReflectionsEnabled || casStrength > 0.0f;
}

// FusionFix's sharp textures: while FSR runs, the mips the render scale would give at the output size, and
// UpscalerLodBias further (AMD's advice: FSR resolves the detail over the jittered frames); LodBias on top always
float textureLodBias = 0.0f;
float upscalerLodBias = -1.0f;

float TextureLodBias()
{
    float bias = textureLodBias;
    if (live.jitter && !live.evaluated && live.width) {
        const float ratio = scale.active && scale.renderWidth ? float(scale.renderWidth) / float(scale.outputWidth) : 1.0f;
        bias += std::log2(ratio) + upscalerLodBias;
    }
    return bias;
}

bool LiveWroteOutput()
{
    return live.wroteOutput;
}

float Halton(unsigned index, unsigned base)
{
    float fraction = 1.0f, result = 0.0f;
    for (; index; index /= base) {
        fraction /= float(base);
        result += fraction * float(index % base);
    }
    return result;
}

// This frame's sub-pixel shift of the scene: Halton(2, 3), at least 16 phases and 8 per output pixel area of a render pixel
void LiveJitter()
{
    live.jitter = LiveActive() && live.previousWroteOutput;
    if (!live.jitter) {
        live.jitterPixels[0] = live.jitterPixels[1] = live.jitterNdc[0] = live.jitterNdc[1] = 0.0f;
        return;
    }
    const float ratio = scale.active && scale.renderWidth ? float(scale.outputWidth) / float(scale.renderWidth) : 1.0f;
    const unsigned phases = std::max(16u, static_cast<unsigned>(std::ceil(8.0f * ratio * ratio)));
    const unsigned index = live.jitterIndex++ % phases + 1;
    live.jitterPixels[0] = Halton(index, 2) - 0.5f;
    live.jitterPixels[1] = Halton(index, 3) - 0.5f;
    live.jitterNdc[0] = 2.0f * live.jitterPixels[0] / float(live.width);
    live.jitterNdc[1] = -2.0f * live.jitterPixels[1] / float(live.height);
}

// This frame's back buffer, looked up at its first use: with several buffers each frame renders into the next one
bool LiveBackBuffer(IDirect3DDevice9* device)
{
    if (live.width) return true;
    if (live.backBufferChecked) return false;
    live.backBufferChecked = true;
    UseShaderTable(device);
    IDirect3DSurface9* surface = nullptr;
    if (FAILED(IDirect3DDevice9_GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &surface)) || !surface) return false;
    D3DSURFACE_DESC desc{};
    if (SUCCEEDED(IDirect3DSurface9_GetDesc(surface, &desc)) && desc.MultiSampleType == D3DMULTISAMPLE_NONE &&
        fsr_live::ValidSize(desc.Width, desc.Height)) {
        live.backBuffer = surface;
        live.width = desc.Width;
        live.height = desc.Height;
        LiveJitter();
    }
    IDirect3DSurface9_Release(surface);
    return live.width != 0;
}

void CaptureContactDepthEncoder(IDirect3DDevice9* device)
{
    IDirect3DVertexShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &shader)) || !shader) return;
    const auto hash = LookupShader(shader).hash;
    if (hash != shader_bytecode::SikkmodBumpDepth && hash != shader_bytecode::SikkmodAlphaTestDepth) return;

    float scale[4]{};
    if (FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, 4, scale, 1)) ||
        !std::isfinite(scale[0]) || scale[0] <= 0.0f) return;
    const float decodeScale = 1.0f / scale[0];
    if (!std::isfinite(decodeScale)) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    D3DSURFACE_DESC desc{};
    constexpr GUID Texture9 = {0x85c31227, 0x3de5, 0x4f00, {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}};
    // This buffer has been identified by its actual depth encoder this frame, even if no
    // shadow-casting light has reached ShadowBlur yet. Contact shadows and SSR can use this fallback.
    if (target != live.backBuffer && SUCCEEDED(IDirect3DSurface9_GetDesc(target, &desc)) &&
        desc.Width == live.width && desc.Height == live.height && desc.Format == D3DFMT_A8R8G8B8) {
        if (SUCCEEDED(IDirect3DSurface9_GetContainer(target, Texture9, reinterpret_cast<void**>(&contactDepthFallback))))
            contactDepthFallbackScale = decodeScale;
    }
    IDirect3DSurface9_Release(target);
}

// The packed depth into the copy the scene-end passes read, once per frame at the first ShadowBlur draw
void CopySceneDepth(IDirect3DDevice9* device)
{
    live.sceneDepthFresh = true;
    D3DSURFACE_DESC desc{};
    IDirect3DSurface9* packed = nullptr;
    if (FAILED(IDirect3DTexture9_GetLevelDesc(live.packedDepth, 0, &desc)) ||
        FAILED(IDirect3DTexture9_GetSurfaceLevel(live.packedDepth, 0, &packed))) {
        live.sceneDepthFresh = false;
        return;
    }
    D3DSURFACE_DESC copyDesc{};
    if (live.sceneDepth && (FAILED(IDirect3DTexture9_GetLevelDesc(live.sceneDepth, 0, &copyDesc)) ||
            copyDesc.Width != desc.Width || copyDesc.Height != desc.Height || copyDesc.Format != desc.Format)) {
        if (live.sceneDepthSurface) IDirect3DSurface9_Release(live.sceneDepthSurface);
        IDirect3DTexture9_Release(live.sceneDepth);
        live.sceneDepthSurface = nullptr;
        live.sceneDepth = nullptr;
    }
    HRESULT result = S_OK;
    if (!live.sceneDepth) {
        result = IDirect3DDevice9_CreateTexture(device, desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, desc.Format,
            D3DPOOL_DEFAULT, &live.sceneDepth, nullptr);
        if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(live.sceneDepth, 0, &live.sceneDepthSurface);
    }
    if (SUCCEEDED(result)) result = original.StretchRect(device, packed, nullptr, live.sceneDepthSurface, nullptr, D3DTEXF_NONE);
    IDirect3DSurface9_Release(packed);
    if (FAILED(result)) {
        live.sceneDepthFresh = false;
        live.sceneDepthFailed = true;
        Log("error stage=scene-depth-copy hresult=0x%08X", unsigned(result));
    }
}

// The packed depth as the scene-end passes read it: this frame's copy, or the game's texture when there was none
IDirect3DTexture9* SceneDepth()
{
    return live.sceneDepthFresh && live.sceneDepth ? live.sceneDepth : live.packedDepth;
}

void LiveProbe(IDirect3DDevice9* device)
{
    // The copy at the first draw that reads the packed depth, while Sikkmod's own passes find it whole: not only the
    // first ShadowBlur. A view without a shadowed lamp has none, and the scene-end passes got the texture as the end
    // of the scene leaves it, all white: no surface for the rays, no DXR reflections (or occlusion) until a turn
    // brought such a lamp into view
    // The packed depth itself is found only at a ShadowBlur draw: without one yet this frame, the buffer the depth
    // encoder was seen writing (with its decode scale) stands for it, taken once a draw reads it
    IDirect3DTexture9* const packed = live.packedDepth ? live.packedDepth :
        (contactDepthFallback && contactDepthFallbackScale > 0 ? contactDepthFallback : nullptr);
    if (packed && !live.sceneDepthFresh && !live.sceneDepthFailed && !live.evaluated) {
        IDirect3DPixelShader9* shader = nullptr;
        if (SUCCEEDED(IDirect3DDevice9_GetPixelShader(device, &shader)) && shader) {
            const auto& metadata = LookupShader(shader);
            bool reads = live.packedDepth && shader_bytecode::IsShadowBlur(metadata);
            if (!reads && metadata.depthSampler >= 0) {
                IDirect3DBaseTexture9* bound = nullptr;
                if (SUCCEEDED(IDirect3DDevice9_GetTexture(device, DWORD(metadata.depthSampler), &bound)) && bound) {
                    reads = bound == reinterpret_cast<IDirect3DBaseTexture9*>(packed);
                    IDirect3DBaseTexture9_Release(bound);
                }
            }
            if (reads && !live.packedDepth) {
                IDirect3DTexture9_AddRef(packed);
                live.packedDepth = packed;
                live.clipDepthScale = contactDepthFallbackScale;
                contactConstantsReady = false;
            }
            if (reads) CopySceneDepth(device);
        }
    }
    const bool wantsInputs = LiveActive() || indirectLightEnabled || occlusionEnabled || contactEnabled || screenReflectionsEnabled;
    const bool wantsCamera = wantsInputs && !live.cameraSeen;
    const bool wantsFallback = (contactEnabled || screenReflectionsEnabled || rtEnabled) &&
        !live.packedDepth && !contactDepthFallback;
    const bool wantsDepth = wantsInputs && !live.packedDepth;
    if (live.evaluated || (!wantsCamera && !wantsDepth) || !LiveBackBuffer(device)) return;
    IDirect3DPixelShader9* pixelShader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &pixelShader)) || !pixelShader) return;
    const auto& pixel = LookupShader(pixelShader);
    if (wantsFallback && pixel.depthEncodeRG && pixel.depthEncodeBA) CaptureContactDepthEncoder(device);
    if (pixel.depthSampler < 0 && !pixel.nativeGBuffer) return;

    if (shader_bytecode::IsShadowBlur(pixel)) {
        if (!wantsDepth) return;
        IDirect3DBaseTexture9* texture = nullptr;
        if (FAILED(IDirect3DDevice9_GetTexture(device, pixel.depthSampler, &texture)) || !texture) return;
        DWORD srgb = 0;
        float constant[4]{};
        // Both Sikkmod's and our ShadowBlur_BlurBuffer preshader leave fScene_FarZ * 4 in c0.x.
        if (IDirect3DBaseTexture9_GetType(texture) != D3DRTYPE_TEXTURE ||
            FAILED(IDirect3DDevice9_GetSamplerState(device, pixel.depthSampler, D3DSAMP_SRGBTEXTURE, &srgb)) || srgb ||
            FAILED(IDirect3DDevice9_GetPixelShaderConstantF(device, 0, constant, 1))) {
            IDirect3DBaseTexture9_Release(texture);
            return;
        }
        live.packedDepth = reinterpret_cast<IDirect3DTexture9*>(texture);
        live.clipDepthScale = constant[0];
        contactConstantsReady = false;
        return;
    }

    // The first scene draw that reads depth into the back buffer's size holds the camera, as in the captures
    if (!wantsCamera) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    D3DSURFACE_DESC desc{};
    const HRESULT described = IDirect3DSurface9_GetDesc(target, &desc);
    IDirect3DSurface9_Release(target);
    if (FAILED(described) || desc.Width != live.width || desc.Height != live.height) return;
    IDirect3DVertexShader9* vertexShader = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &vertexShader)) || !vertexShader) return;
    const auto& vertex = LookupShader(vertexShader);
    if (vertex.objectToClip < 0 || vertex.objectToWorld < 0) return;
    fsr_live::CameraConstants constants{};
    if (FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertex.objectToClip, &constants.objectToClip[0][0], 4)) ||
        FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertex.objectToWorld, &constants.objectToWorld[0][0], 3))) return;
    // Not every such draw holds the scene's camera: at the head of a stairwell the first was a lone object of the
    // ambient pass (vertex shader 0x4B24E2CC) whose object-to-world register is not its placement, and the camera
    // recovered from it had its eye 2000 units off, a near plane of 0.01 and 18 degrees of view. Everything traced
    // from it missed the depth: no ray-traced reflections, occlusion or bounce there. The game's camera has a near
    // plane of a few units; one that is not plausible waits for the next draw
    bool plausible = false;
    try {
        const auto camera = fsr_live::RecoverCamera(constants);
        plausible = std::isfinite(camera.nearPlane) && camera.nearPlane >= 0.5 && std::isfinite(camera.verticalFov) &&
            camera.verticalFov > 0.05 && camera.verticalFov < 3.0;
    } catch (const std::runtime_error&) {
    }
    if (!plausible) {
        static std::array<std::uint64_t, 8> logged{};
        if (std::find(logged.begin(), logged.end(), vertex.hash) == logged.end()) {
            if (auto free = std::find(logged.begin(), logged.end(), 0ull); free != logged.end()) {
                *free = vertex.hash;
                Log("status stage=live-camera-rejected vertex_shader=0x%016llX", static_cast<unsigned long long>(vertex.hash));
            }
        }
        return;
    }
    live.camera = constants;
    live.cameraSeen = true;
    contactConstantsReady = false;
}

ReflectionDraw::ReflectionDraw(IDirect3DDevice9* device)
{
    if (!reflectionFilterEnabled || live.evaluated) return;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return;
    UseShaderTable(device);
    const auto slot = LookupShader(shader).reflectionSceneSampler;
    if (slot < 0 || !LiveBackBuffer(device)) return;

    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    if (!mainScene) return;

    IDirect3DBaseTexture9* texture = nullptr;
    if (FAILED(IDirect3DDevice9_GetTexture(device, slot, &texture)) || !texture) return;
    auto* filtered = reflectionScene.Filter(device, original, texture);
    if (!filtered || FAILED(original.SetTexture(device, slot, reinterpret_cast<IDirect3DBaseTexture9*>(filtered)))) {
        IDirect3DBaseTexture9_Release(texture);
        return;
    }
    device_ = device;
    slot_ = slot;
    scene_ = texture;
    static bool reported = false;
    if (!reported) {
        Log("status stage=reflection-filter-active slot=%lu", static_cast<unsigned long>(slot_));
        reported = true;
    }
}

MotionDraw::MotionDraw(IDirect3DDevice9* device, std::uint64_t call)
{
    // GBufferDraw takes the extra targets away when neither pass wants them
    applied_ = Apply(device, call);
}

bool MotionDraw::Apply(IDirect3DDevice9* device, std::uint64_t call)
{
    if (!motion.enabled || !LiveActive() || live.evaluated || !LiveBackBuffer(device)) return false;
    IDirect3DPixelShader9* pixel = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &pixel)) || !pixel) return false;
    UseShaderTable(device);
    // LookupShader takes the references; the device keeps both shaders alive through the draw
    const auto& pixelMetadata = LookupShader(pixel);
    if (!pixelMetadata.depthEncodeRG || !pixelMetadata.depthEncodeBA) return false;
    IDirect3DVertexShader9* vertex = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &vertex)) || !vertex) return false;
    const auto& vertexMetadata = LookupShader(vertex);
    const int scaleRegister = object_motion::DepthScaleRegister(vertexMetadata.hash);
    if (scaleRegister < 0 || vertexMetadata.objectToClip < 0) return false;

    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return false;
    D3DSURFACE_DESC desc{};
    const HRESULT described = IDirect3DSurface9_GetDesc(target, &desc);
    const bool sceneDepth = SUCCEEDED(described) && target != live.backBuffer && desc.Width == live.width &&
        desc.Height == live.height && desc.Format == D3DFMT_A8R8G8B8 && desc.MultiSampleType == D3DMULTISAMPLE_NONE;
    DWORD blend = 0, srgb = 0;
    IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend);
    IDirect3DDevice9_GetRenderState(device, D3DRS_SRGBWRITEENABLE, &srgb);
    if (!sceneDepth || blend || srgb) {
        IDirect3DSurface9_Release(target);
        return false;
    }

    if (motion.device != device || motion.width != desc.Width || motion.height != desc.Height) {
        UnbindMotion(device);
        ReleaseMotion();
        motion.device = device;
        HRESULT result = IDirect3DDevice9_CreateTexture(device, desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
            D3DPOOL_DEFAULT, &motion.texture, nullptr);
        if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(motion.texture, 0, &motion.surface);
        if (FAILED(result)) {
            Log("error stage=object-motion-target hresult=0x%08X", unsigned(result));
            ReleaseMotion();
            motion.enabled = false;
            IDirect3DSurface9_Release(target);
            return false;
        }
        motion.width = desc.Width;
        motion.height = desc.Height;
    }
    if (!motion.cleared) {
        // Zero is "no object motion": the camera's motion is used where no depth-pass draw writes
        UnbindMotion(device);
        D3DVIEWPORT9 viewport{};
        DWORD scissor = FALSE;
        IDirect3DDevice9_GetViewport(device, &viewport);
        IDirect3DDevice9_GetRenderState(device, D3DRS_SCISSORTESTENABLE, &scissor);
        original.SetRenderTarget(device, 0, motion.surface);
        IDirect3DDevice9_SetRenderState(device, D3DRS_SCISSORTESTENABLE, FALSE);
        original.Clear(device, 0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        IDirect3DDevice9_SetRenderState(device, D3DRS_SCISSORTESTENABLE, scissor);
        original.SetRenderTarget(device, 0, target);
        IDirect3DDevice9_SetViewport(device, &viewport);
        motion.cleared = true;
    }
    IDirect3DSurface9_Release(target);

    auto* patched = motion.shaders.Get(device, pixel, pixelMetadata.hash);
    if (!patched) {
        ++motion.skipped;
        DescribeDraw(device, vertexMetadata.hash, motion.unsupported, "object-motion-skipped");
        return false;
    }

    // mObjectToClip before JitterDraw shifts it, as the helper's camera matrices are
    object_motion::Matrix current{};
    float scale[4]{};
    if (FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertexMetadata.objectToClip, &current[0][0], 4)) ||
        FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, scaleRegister, scale, 1)) || !(scale[0] > 0.0f)) return false;
    const object_motion::Matrix* previous = nullptr;
    if (call) {
        IDirect3DVertexBuffer9* buffer = nullptr;
        UINT offset = 0, stride = 0;
        IDirect3DIndexBuffer9* indices = nullptr;
        IDirect3DDevice9_GetStreamSource(device, 0, &buffer, &offset, &stride);
        IDirect3DDevice9_GetIndices(device, &indices);
        std::uint64_t geometry = call * 0x100000001b3ull;
        for (const std::uint64_t part : {std::uint64_t(reinterpret_cast<std::uintptr_t>(buffer)), std::uint64_t(offset),
                 std::uint64_t(stride), std::uint64_t(reinterpret_cast<std::uintptr_t>(indices)), vertexMetadata.hash})
            geometry = (geometry ^ part) * 0x100000001b3ull;
        if (buffer) IDirect3DVertexBuffer9_Release(buffer);
        if (indices) IDirect3DIndexBuffer9_Release(indices);
        const auto key = motion.history.Key(geometry);
        previous = motion.history.Previous(key);
        motion.history.Store(key, current);
    }
    object_motion::Constants constants{};
    if (!object_motion::Prepare(current, previous, 1.0f / scale[0], live.width, live.height, constants)) previous = nullptr;
    if (!previous) constants[0] = constants[1] = constants[2] = {};

    if (FAILED(IDirect3DDevice9_GetPixelShaderConstantF(device, object_motion::FirstConstant, saved_[0].data(),
            object_motion::ConstantCount)) ||
        FAILED(IDirect3DDevice9_SetPixelShaderConstantF(device, object_motion::FirstConstant, constants[0].data(),
            object_motion::ConstantCount))) return false;
    if (!BindExtraTargets(device, motion.surface, nullptr)) {
        IDirect3DDevice9_SetPixelShaderConstantF(device, object_motion::FirstConstant, saved_[0].data(), object_motion::ConstantCount);
        UnbindMotion(device);
        return false;
    }
    IDirect3DDevice9_SetPixelShader(device, patched);
    device_ = device;
    shader_ = pixel;
    motion.written = true;
    ++motion.draws;
    motion.matched += previous != nullptr;
    if (!motion.reported) {
        Log("status stage=object-motion-active vertex_shader=0x%016llX pixel_shader=0x%016llX size=%ux%u",
            static_cast<unsigned long long>(vertexMetadata.hash), static_cast<unsigned long long>(pixelMetadata.hash),
            motion.width, motion.height);
        motion.reported = true;
    }
    return true;
}

GBufferDraw::GBufferDraw(IDirect3DDevice9* device, bool motionApplied)
{
    if (!Apply(device) && !motionApplied) UnbindMotion(device);
}

bool GBufferDraw::Apply(IDirect3DDevice9* device)
{
    auto& g = gbufferTargets;
    const bool wantsReflections = screenReflectionsEnabled || (rtReflections && LiveActive());
    if (g.failed || (!indirectLightEnabled && !occlusionEnabled && !wantsReflections) ||
        live.evaluated || !LiveBackBuffer(device)) return false;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return false;
    UseShaderTable(device);
    // LookupShader takes the reference; the device keeps the shader alive through the draw
    const auto& metadata = LookupShader(shader);
    if ((!metadata.nativeGBuffer && metadata.diffuseSampler < 0) || metadata.depthEncodeRG || !metadata.hash ||
        detail_texture::Glass(metadata.hash) ||
        metadata.hash == 0xd27b55c3ff8cc1d2 || metadata.hash == 0xe86cb595fcd5831f) return false;
    // The ambient pass: into the scene, opaque (the fill and light passes add up with blending)
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return false;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    // Sikkmod writes the scene through sRGB conversion, which D3D9 applies to every target alike: the targets are
    // read back with the same conversion, so normals and colours come back as written
    DWORD blend = 0, srgb = 0;
    IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend);
    IDirect3DDevice9_GetRenderState(device, D3DRS_SRGBWRITEENABLE, &srgb);
    if (!mainScene || blend) return false;

    if (g.device != device || g.width != live.width || g.height != live.height) {
        UnbindMotion(device);
        ReleaseGBuffer();
        g.device = device;
        HRESULT result = S_OK;
        for (unsigned i = 0; i < 2 && SUCCEEDED(result); ++i) {
            result = IDirect3DDevice9_CreateTexture(device, live.width, live.height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                D3DPOOL_DEFAULT, &g.textures[i], nullptr);
            if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(g.textures[i], 0, &g.surfaces[i]);
        }
        if (FAILED(result)) {
            Log("error stage=gbuffer-targets hresult=0x%08X", unsigned(result));
            ReleaseGBuffer();
            g.failed = true;
            return false;
        }
        g.width = live.width;
        g.height = live.height;
    }
    if (wantsReflections && !g.surfaces[2] && !g.specularUnavailable) {
        D3DCAPS9 caps{};
        HRESULT result = IDirect3DDevice9_GetDeviceCaps(device, &caps);
        if (SUCCEEDED(result) && caps.NumSimultaneousRTs < 4) result = D3DERR_NOTAVAILABLE;
        if (SUCCEEDED(result)) result = IDirect3DDevice9_CreateTexture(device, g.width, g.height, 1, D3DUSAGE_RENDERTARGET,
            D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g.textures[2], nullptr);
        if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(g.textures[2], 0, &g.surfaces[2]);
        if (FAILED(result)) {
            g.specularUnavailable = true;
            Log("error stage=gbuffer-specular-target hresult=0x%08X", unsigned(result));
        }
    }
    // All draws sharing the specular target must agree on its sRGB encoding.
    const bool reflections = wantsReflections && g.surfaces[2] &&
        (!g.specularWritten || g.specularSrgb == (srgb != 0));
    if (!reflections && !indirectLightEnabled && !occlusionEnabled) return false;
    // Let the native reflection run until the replacement resources and this frame's inputs are available.
    const bool replaceNative = reflections && cas.device == device && cas.reflectionHealthy &&
        cas.desc.Width == g.width && cas.desc.Height == g.height && live.cameraSeen && (live.packedDepth || contactDepthFallback);
    // Characters, the arms and the weapon in hand: skinned vertex shaders, marked for the skin scatter
    IDirect3DVertexShader9* vertex = nullptr;
    const bool skinned = SUCCEEDED(IDirect3DDevice9_GetVertexShader(device, &vertex)) && vertex && LookupShader(vertex).skinned;
    const bool native = metadata.nativeGBuffer;
    IDirect3DPixelShader9* patched = nullptr;
    if (!native) {
        // After the targets: making them anew forgets the shader copies too
        // A white specular map with full alpha is the placeholder FEAR binds to a material without its own (a cardboard box
        // had white FFFFFD at alpha 1, beside one with its real map at 0x32 and 0.4): Sikkmod's roughness falls with the
        // map's level, so the box became a mirror of the room. Such a map gets the default material, as a shader without one
        bool defaultSpecular = false;
        if (reflections && metadata.specularSampler >= 0) {
            IDirect3DBaseTexture9* texture = nullptr;
            if (SUCCEEDED(IDirect3DDevice9_GetTexture(device, metadata.specularSampler, &texture)) && texture) {
                bool fresh = false;
                if (const auto* measured = detailScores.Get(texture, fresh); measured && measured->readable) {
                    defaultSpecular = measured->shine >= 0.9f && measured->gloss >= 0.98f;
                    static unsigned logged = 0;
                    if (fresh && defaultSpecular && logged < 32) {
                        ++logged;
                        D3DSURFACE_DESC level{};
                        if (IDirect3DBaseTexture9_GetType(texture) == D3DRTYPE_TEXTURE)
                            IDirect3DTexture9_GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(texture), 0, &level);
                        Log("status stage=gbuffer-white-specular texture=%p size=%ux%u format=0x%08X shine=%.3f gloss=%.3f shader=0x%016llX",
                            static_cast<void*>(texture), level.Width, level.Height, unsigned(level.Format), measured->shine,
                            measured->gloss, static_cast<unsigned long long>(metadata.hash));
                    }
                }
                IDirect3DBaseTexture9_Release(texture);
            }
        }
        patched = g.shaders.Get(device, shader, metadata, skinned, reflections,
            replaceNative && metadata.reflectionSceneSampler >= 0, defaultSpecular);
        if (!patched) {
            static std::array<std::uint64_t, 16> logged{};
            const std::uint64_t key = metadata.hash ^ (skinned ? 1 : 0);
            if (std::find(logged.begin(), logged.end(), key) == logged.end()) {
                if (auto free = std::find(logged.begin(), logged.end(), 0ull); free != logged.end()) {
                    *free = key;
                    Log("status stage=gbuffer-skipped shader=0x%016llX skinned=%d reason=no-tangent-frame-or-diffuse-read",
                        static_cast<unsigned long long>(metadata.hash), skinned);
                }
            }
            return false;
        }
    }
    if (!g.cleared) {
        // Alpha 0: nothing drawn there, the effects fall back to what they reconstruct from depth
        UnbindMotion(device);
        IDirect3DSurface9* scene = nullptr;
        if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &scene)) || !scene) return false;
        D3DVIEWPORT9 viewport{};
        DWORD scissor = FALSE;
        IDirect3DDevice9_GetViewport(device, &viewport);
        IDirect3DDevice9_GetRenderState(device, D3DRS_SCISSORTESTENABLE, &scissor);
        HRESULT cleared = original.SetRenderTarget(device, 0, g.surfaces[0]);
        if (SUCCEEDED(cleared) && !BindExtraTargets(device, g.surfaces[1], g.surfaces[2])) cleared = E_FAIL;
        IDirect3DDevice9_SetRenderState(device, D3DRS_SCISSORTESTENABLE, FALSE);
        if (SUCCEEDED(cleared)) cleared = original.Clear(device, 0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        IDirect3DDevice9_SetRenderState(device, D3DRS_SCISSORTESTENABLE, scissor);
        UnbindMotion(device);
        original.SetRenderTarget(device, 0, scene);
        IDirect3DSurface9_Release(scene);
        IDirect3DDevice9_SetViewport(device, &viewport);
        if (FAILED(cleared)) return false;
        g.cleared = true;
    }
    if (!BindExtraTargets(device, g.surfaces[0], g.surfaces[1], reflections ? g.surfaces[2] : nullptr)) {
        UnbindMotion(device);
        return false;
    }
    if (patched) {
        IDirect3DDevice9_SetPixelShader(device, patched);
        device_ = device;
        shader_ = shader;
    }
    g.written = true;
    g.srgb = srgb != 0;
    if (reflections) {
        g.specularWritten = true;
        g.specularSrgb = srgb != 0;
    }
    if (skinned) {
        ++g.skinnedDraws;
        if (!g.skinnedReported) {
            Log("status stage=gbuffer-skinned shader=0x%016llX", static_cast<unsigned long long>(metadata.hash));
            g.skinnedReported = true;
        }
    }
    if (!g.reported) {
        Log("status stage=gbuffer-active shader=0x%016llX size=%ux%u srgb=%d native=%d",
            static_cast<unsigned long long>(metadata.hash), g.width, g.height, g.srgb, native ? 1 : 0);
        g.reported = true;
    }
    return true;
}

bool matteSpecularPlaceholder = true;
// 1x1 default materials: [0] read as stored, [1] through sRGB conversion (the same linear 0.2)
struct {
    IDirect3DDevice9* device = nullptr;
    std::array<IDirect3DTexture9*, 2> textures{};
    bool failed = false;
} defaultSpecular;

bool WhiteSpecularPlaceholder(IDirect3DBaseTexture9* texture)
{
    bool fresh = false;
    const auto* measured = detailScores.Get(texture, fresh);
    return measured && measured->readable && measured->shine >= 0.9f && measured->gloss >= 0.98f;
}

IDirect3DTexture9* DefaultSpecularTexture(IDirect3DDevice9* device, bool srgb)
{
    auto& d = defaultSpecular;
    if (d.device != device) {
        for (auto*& texture : d.textures) {
            if (texture && d.device) IDirect3DTexture9_Release(texture);
            texture = nullptr;
        }
        d.device = device;
        d.failed = false;
    }
    if (d.failed) return nullptr;
    if (!d.textures[srgb]) {
        IDirect3DTexture9* texture = nullptr;
        D3DLOCKED_RECT locked{};
        HRESULT result = IDirect3DDevice9_CreateTexture(device, 1, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr);
        if (SUCCEEDED(result)) result = IDirect3DTexture9_LockRect(texture, 0, &locked, nullptr, 0);
        if (SUCCEEDED(result)) {
            // Grey 0.2 linear (0x7C through sRGB), gloss 0.15 in alpha
            const DWORD grey = srgb ? 0x7C : 0x33;
            *static_cast<DWORD*>(locked.pBits) = (0x26u << 24) | (grey << 16) | (grey << 8) | grey;
            IDirect3DTexture9_UnlockRect(texture, 0);
            d.textures[srgb] = texture;
        } else {
            if (texture) IDirect3DTexture9_Release(texture);
            d.failed = true;
            Log("error stage=default-specular-texture hresult=0x%08X", unsigned(result));
            return nullptr;
        }
    }
    return d.textures[srgb];
}

SpecularPlaceholderDraw::SpecularPlaceholderDraw(IDirect3DDevice9* device)
{
    if (!matteSpecularPlaceholder || live.evaluated) return;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return;
    // LookupShader takes the returned reference
    const auto& metadata = LookupShader(shader);
    if (metadata.specularSampler < 0) return;
    const DWORD slot = DWORD(metadata.specularSampler);
    IDirect3DBaseTexture9* texture = nullptr;
    if (FAILED(IDirect3DDevice9_GetTexture(device, slot, &texture)) || !texture) return;
    if (!WhiteSpecularPlaceholder(texture)) {
        IDirect3DBaseTexture9_Release(texture);
        return;
    }
    DWORD srgb = FALSE;
    IDirect3DDevice9_GetSamplerState(device, slot, D3DSAMP_SRGBTEXTURE, &srgb);
    auto* replacement = DefaultSpecularTexture(device, srgb != FALSE);
    if (!replacement || FAILED(original.SetTexture(device, slot, reinterpret_cast<IDirect3DBaseTexture9*>(replacement)))) {
        IDirect3DBaseTexture9_Release(texture);
        return;
    }
    device_ = device;
    slot_ = slot;
    saved_ = texture;
    static bool reported = false;
    if (!reported) {
        Log("status stage=matte-specular-placeholder shader=0x%016llX slot=%lu", static_cast<unsigned long long>(metadata.hash),
            static_cast<unsigned long>(slot));
        reported = true;
    }
}

DetailDraw::DetailDraw(IDirect3DDevice9* device)
{
    detailTrace.valid = false;
    if (!detailEnabled && !bicubicEnabled && specularAntialias <= 0.0f) return;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return;
    UseShaderTable(device);
    // LookupShader takes the reference; the device keeps the shader alive through the draw
    const auto& metadata = LookupShader(shader);
    if (metadata.diffuseSampler < 0 || metadata.depthEncodeRG || !metadata.hash || !LiveBackBuffer(device)) return;
    // Sikkmod's sky and skybox (rigid/solid/sky.fxo, skybox.fxo) are not surfaces
    if (shader_bytecode::IsSkyMaterial(metadata) || detail_texture::Glass(metadata.hash)) return;
    // The world only: characters' faces, skin and clothes, and the arms and weapon in hand, are skinned models,
    // which share Sikkmod's pixel shaders with the world but not its vertex shaders
    IDirect3DVertexShader9* vertex = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &vertex)) || !vertex || LookupShader(vertex).skinned) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    if (!mainScene) return;
    const auto& patched = detailShaders.Get(device, shader, metadata);
    auto* detail = detailShaders.Texture(device);
    if (!patched.shader || !detail) return;
    const float strength = detailEnabled ? DetailStrength(device, metadata) * detailZoomFade : 0.0f;
    if (strength < 0.02f && !bicubicEnabled && specularAntialias <= 0.0f) return;
    // The diffuse map's size for the bicubic filter. A diffuse map the game renders into (the scope's view, which its
    // lens shows) is no material: the draw stays as it is
    float width = 0, height = 0;
    bool rendered = false;
    if (IDirect3DBaseTexture9* diffuse = nullptr; SUCCEEDED(IDirect3DDevice9_GetTexture(device, metadata.diffuseSampler, &diffuse)) && diffuse) {
        D3DSURFACE_DESC desc{};
        if (IDirect3DBaseTexture9_GetType(diffuse) == D3DRTYPE_TEXTURE &&
            SUCCEEDED(IDirect3DTexture9_GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(diffuse), 0, &desc))) {
            width = float(desc.Width);
            height = float(desc.Height);
            rendered = (desc.Usage & D3DUSAGE_RENDERTARGET) != 0 || desc.Pool == D3DPOOL_DEFAULT;
        }
        IDirect3DBaseTexture9_Release(diffuse);
    }
    if (rendered) return;
    const auto constants = detail_texture::Constants(detailSettings, strength, detailRelief, width, height, bicubicEnabled,
        specularAntialias, specularAntialiasLimit);
    constants_ = patched.constants;
    for (std::size_t i = 0; i < constants_.size(); ++i) {
        IDirect3DDevice9_GetPixelShaderConstantF(device, constants_[i], &savedConstants_[4 * i], 1);
        IDirect3DDevice9_SetPixelShaderConstantF(device, constants_[i], &constants[4 * i], 1);
    }

    slot_ = patched.sampler;
    for (std::size_t i = 0; i < States.size(); ++i) IDirect3DDevice9_GetSamplerState(device, slot_, States[i], &saved_[i]);
    IDirect3DDevice9_GetTexture(device, slot_, &texture_);
    // Anisotropic 16x, the device's limit at most: on walls seen at a slant the grain otherwise smears into streaks
    static const DWORD anisotropyLimit = std::min<DWORD>(16, material_filtering::AnisotropyLimit(device));
    const DWORD values[States.size()] = {D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTEXF_LINEAR, D3DTEXF_ANISOTROPIC,
        D3DTEXF_LINEAR, std::max<DWORD>(anisotropyLimit, 1), FALSE, 0};
    for (std::size_t i = 0; i < States.size(); ++i) IDirect3DDevice9_SetSamplerState(device, slot_, States[i], values[i]);
    original.SetTexture(device, slot_, reinterpret_cast<IDirect3DBaseTexture9*>(detail));
    IDirect3DDevice9_SetPixelShader(device, patched.shader);
    device_ = device;
    shader_ = shader;
    static bool reported = false;
    if (!reported) {
        Log("status stage=detail-textures-active shader=0x%016llX sampler=s%lu", static_cast<unsigned long long>(metadata.hash),
            static_cast<unsigned long>(slot_));
        reported = true;
    }
}

NoiseDraw::NoiseDraw(IDirect3DDevice9* device)
{
    if (!temporalNoiseEnabled || !live.jitter || live.evaluated || !LiveActive()) return;
    IDirect3DPixelShader9* shader = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &shader)) || !shader) return;
    UseShaderTable(device);
    // LookupShader takes the reference; the device keeps the shader alive through the draw
    const auto& metadata = LookupShader(shader);
    if (metadata.depthSampler < 0 || !metadata.hash) return;
    const auto& patched = noiseShaders.Get(device, shader, metadata.hash);
    if (!patched.shader) return;
    const float offset[4] = {temporal_noise::Offset(live.jitterIndex), 0.0f, 0.0f, 0.0f};
    if (FAILED(IDirect3DDevice9_GetPixelShaderConstantF(device, patched.constant, saved_, 1)) ||
        FAILED(IDirect3DDevice9_SetPixelShaderConstantF(device, patched.constant, offset, 1))) return;
    if (FAILED(IDirect3DDevice9_SetPixelShader(device, patched.shader))) {
        IDirect3DDevice9_SetPixelShaderConstantF(device, patched.constant, saved_, 1);
        return;
    }
    device_ = device;
    shader_ = shader;
    constant_ = patched.constant;
    static bool reported = false;
    if (!reported) {
        Log("status stage=temporal-noise-active shader=0x%016llX constant=c%lu", static_cast<unsigned long long>(metadata.hash),
            static_cast<unsigned long>(patched.constant));
        reported = true;
    }
}

// The camera of the frame the indirect light's history was made in, for its reprojection
fsr_live::Matrix indirectPreviousViewProjection{};
bool indirectPreviousValid = false;
bool indirectAppliedThisFrame = false;

void ApplySceneLighting(IDirect3DDevice9* device, IDirect3DSurface9* source, const FrameDiffuse& diffuse)
{
    const bool indirectLighting = (indirectLightEnabled || occlusionEnabled) && live.packedDepth;
    const bool reflections = (screenReflectionsEnabled || (rtReflections && LiveActive())) && gbufferTargets.specularWritten;
    if (!live.cameraSeen || (!indirectLighting && !reflections)) return;
    auto* depth = live.packedDepth ? SceneDepth() : contactDepthFallback;
    const float depthScale = live.packedDepth ? live.clipDepthScale : contactDepthFallbackScale;
    D3DSURFACE_DESC depthDesc{};
    if (!depth || !std::isfinite(depthScale) || depthScale <= 0 ||
        FAILED(IDirect3DTexture9_GetLevelDesc(depth, 0, &depthDesc)) ||
        depthDesc.Width != live.width || depthDesc.Height != live.height || depthDesc.Format != D3DFMT_A8R8G8B8) return;

    try {
        const auto camera = fsr_live::RecoverCamera(live.camera);
        const auto& w = camera.viewProjection[3];
        const double forwardSquared = fsr_live::Dot3(w, w);
        float inverseScale[2]{}, center[2]{};
        // The view's right, up and forward axes in world space, for the G-buffer's world normals
        float viewAxes[3][4]{};
        for (unsigned i = 0; i < 2; ++i) {
            auto axis = camera.viewProjection[i];
            const double offset = fsr_live::Dot3(axis, w) / forwardSquared;
            for (unsigned j = 0; j < 3; ++j) axis[j] -= offset * w[j];
            const double scale = fsr_live::Dot3(axis, axis);
            if (scale <= 1e-12) return;
            inverseScale[i] = static_cast<float>(std::sqrt(forwardSquared / scale));
            center[i] = static_cast<float>(offset) + (live.jitter ? live.jitterNdc[i] : 0.0f);
            for (unsigned j = 0; j < 3; ++j) viewAxes[i][j] = static_cast<float>(axis[j] / std::sqrt(scale));
        }
        for (unsigned j = 0; j < 3; ++j) viewAxes[2][j] = static_cast<float>(w[j] / std::sqrt(forwardSquared));
        const bool historyValid = indirectLighting && indirectPreviousValid;
        const auto clipToWorld = fsr_live::Inverse(camera.viewProjection);
        const auto reproject = historyValid ?
            fsr_live::Multiply(indirectPreviousViewProjection, clipToWorld) : fsr_live::Matrix{};
        const UINT halfWidth = (live.width + 1) / 2, halfHeight = (live.height + 1) / 2;
        // Moving objects reproject by their own motion where the depth pass wrote it this frame
        IDirect3DTexture9* objectMotion = motion.written && motion.texture && motion.width == live.width &&
            motion.height == live.height ? motion.texture : nullptr;
        float constants[14][4] = {
            {1.0f / live.width, 1.0f / live.height, depthScale, float(camera.zIntercept)},
            {inverseScale[0], inverseScale[1], center[0], center[1]},
            {float(camera.zFromW), indirectLightEnabled ? indirectLightStrength : 0.0f, 120.0f, 2200.0f},
            {temporal_noise::Offset(indirectFrame++), historyValid ? 1.0f : 0.0f, 1.0f / halfWidth, 1.0f / halfHeight},
            {}, {}, {}, {},
            {objectMotion ? 1.0f : 0.0f, 0.0f, 0.0f, 0.15f},
            {occlusionRadius, occlusionEnabled ? occlusionStrength : 0.0f, occlusionThin, 0.0f},
            {viewAxes[0][0], viewAxes[0][1], viewAxes[0][2], 0}, {viewAxes[1][0], viewAxes[1][1], viewAxes[1][2], 0},
            {viewAxes[2][0], viewAxes[2][1], viewAxes[2][2], 0}, {},
        };
        for (unsigned row = 0; row < 4; ++row)
            for (unsigned col = 0; col < 4; ++col) constants[4 + row][col] = static_cast<float>(reproject[row][col]);
        if (indirectLighting) {
            ApplyIndirectPasses(device, source, depth, constants, objectMotion, indirectLightEnabled, occlusionEnabled, diffuse);
            indirectPreviousViewProjection = camera.viewProjection;
            indirectPreviousValid = true;
            indirectAppliedThisFrame = true;
        }
        if (reflections && !(indirectLighting && skinScatterMask && gbufferTargets.skinnedDraws)) {
            if (RtReflectionToApply(live.width, live.height)) {
                // Reproject the current receiver into the frame that produced the DXR texture.
                const auto previous = fsr_live::Multiply(rtLightingPreviousCamera, clipToWorld);
                for (unsigned row = 0; row < 4; ++row)
                    for (unsigned col = 0; col < 4; ++col)
                        constants[4 + row][col] = static_cast<float>(previous[row][col]);
                constants[8][0] = rtLightingPreviousJitter[0];
                constants[8][1] = rtLightingPreviousJitter[1];
                constants[8][2] = live.jitterPixels[0];
                constants[8][3] = live.jitterPixels[1];
            }
            ApplyScreenReflections(device, source, depth, constants);
        }
    } catch (const std::runtime_error&) {
        return;
    }
}

// One list of effects with its own runtime: before FSR on the render-size scene, or after it on the output, both
// before the HUD. Each list is self-contained (an effect that reads LAUNCHPAD's textures needs LAUNCHPAD in its list).
struct EffectsStage {
    const char* name;
    std::vector<std::string> effects;
    fx_effects::Host host;
    bool reload = false;
    unsigned errors = 0;
    LARGE_INTEGER lastFrame{};
};
EffectsStage effectsBefore{"before-fsr", {}, {}, false, 0, {}};
EffectsStage effectsAfter{"after-fsr", {}, {}, false, 0, {}};

// The depth the effects read: Sikkmod's packed depth turned into the encoding of their RESHADE_DEPTH_* definitions
struct EffectsDepthTarget {
    IDirect3DDevice9* device = nullptr;
    IDirect3DTexture9* texture = nullptr;
    IDirect3DSurface9* surface = nullptr;
    IDirect3DPixelShader9* shader = nullptr;
    UINT width = 0, height = 0;
    bool failed = false;
};
EffectsDepthTarget effectsDepth;

void ReleaseEffectsDepth()
{
    if (effectsDepth.surface) IDirect3DSurface9_Release(effectsDepth.surface);
    if (effectsDepth.texture) IDirect3DTexture9_Release(effectsDepth.texture);
    if (effectsDepth.shader) IDirect3DPixelShader9_Release(effectsDepth.shader);
    effectsDepth = {};
}

bool PrepareEffectsDepth(IDirect3DDevice9* device, UINT width, UINT height)
{
    if (effectsDepth.device == device && effectsDepth.width == width && effectsDepth.height == height) return !effectsDepth.failed;
    ReleaseEffectsDepth();
    effectsDepth.device = device;
    effectsDepth.width = width;
    effectsDepth.height = height;
    HRESULT result = IDirect3DDevice9_CreateTexture(device, width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F,
        D3DPOOL_DEFAULT, &effectsDepth.texture, nullptr);
    if (SUCCEEDED(result)) result = IDirect3DTexture9_GetSurfaceLevel(effectsDepth.texture, 0, &effectsDepth.surface);
    if (SUCCEEDED(result)) result = IDirect3DDevice9_CreatePixelShader(device, EffectsDepthPixelShader, &effectsDepth.shader);
    if (FAILED(result)) {
        Log("error stage=effects-depth-create hresult=0x%08X", unsigned(result));
        effectsDepth.failed = true;
    }
    return !effectsDepth.failed;
}

// The camera's vertical field of view in degrees, from the projection
double VerticalFieldOfView(const fsr_live::Camera& camera)
{
    const auto& w = camera.viewProjection[3];
    const double forwardSquared = fsr_live::Dot3(w, w);
    auto axis = camera.viewProjection[1];
    const double offset = fsr_live::Dot3(axis, w) / forwardSquared;
    for (unsigned j = 0; j < 3; ++j) axis[j] -= offset * w[j];
    const double scale = fsr_live::Dot3(axis, axis);
    return scale > 1e-12 ? 2.0 * std::atan(std::sqrt(forwardSquared / scale)) * 57.29577951308232 : 60.0;
}

std::string Utf8Of(const std::wstring& text)
{
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(size_t(std::max(size, 0)), '\0');
    if (size > 0) WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), result.data(), size, nullptr, nullptr);
    return result;
}

// "a, b,c" into trimmed items
std::vector<std::string> SplitList(const std::string& text)
{
    std::vector<std::string> items;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find(',', start);
        if (end == std::string::npos) end = text.size();
        std::string item = text.substr(start, end - start);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.erase(item.begin());
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.pop_back();
        if (!item.empty()) items.push_back(item);
        start = end + 1;
    }
    return items;
}

// The ini's [Effects] and [Effects.Values]; paths are relative to the game's folder
void ReadEffectsSettings(const wchar_t* ini)
{
    wchar_t text[2048]{};
    effectsEnabled = GetPrivateProfileIntW(L"Effects", L"Enabled", 0, ini) != 0;
    effectsReplaceIndirect = GetPrivateProfileIntW(L"Effects", L"ReplaceIndirectLight", 1, ini) != 0;
    GetPrivateProfileStringW(L"Effects", L"FarPlane", L"20000", text, 2048, ini);
    // ('far' is a macro of windows.h)
    const float farPlane = std::wcstof(text, nullptr);
    effectsFarPlane = std::isfinite(farPlane) ? std::clamp(farPlane, 100.0f, 1000000.0f) : 20000.0f;
    wchar_t game[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, game, MAX_PATH);
    const std::filesystem::path folder = length ? std::filesystem::path(game).parent_path() : std::filesystem::path();
    GetPrivateProfileStringW(L"Effects", L"ShaderPath", L"reshade-shaders\\Shaders\\iMMERSE", text, 2048, ini);
    effectsSettings.shaderDirectory = folder / text;
    GetPrivateProfileStringW(L"Effects", L"TexturePath", L"reshade-shaders\\Textures\\iMMERSE", text, 2048, ini);
    effectsSettings.textureDirectory = folder / text;
    GetPrivateProfileStringW(L"Effects", L"Effects", L"MartysMods_LAUNCHPAD.fx, MartysMods_RTGI_DIFFUSE.fx", text, 2048, ini);
    effectsBefore.effects = SplitList(Utf8Of(text));
    GetPrivateProfileStringW(L"Effects", L"AfterUpscale", L"", text, 2048, ini);
    effectsAfter.effects = SplitList(Utf8Of(text));
    GetPrivateProfileStringW(L"Effects", L"FovDefinition", L"_MARTYSMODS_GLOBAL_FOV", text, 2048, ini);
    effectsFovDefinition = Utf8Of(text);
    GetPrivateProfileStringW(L"Effects", L"Definitions", L"", text, 2048, ini);
    effectsSettings.definitions.clear();
    for (const auto& item : SplitList(Utf8Of(text))) {
        const size_t equals = item.find('=');
        effectsSettings.definitions.emplace_back(item.substr(0, equals), equals == std::string::npos ? "1" : item.substr(equals + 1));
    }
    // Each key of [Effects.Values] is a setting's name, its value what the effect gets instead of its default
    std::vector<wchar_t> section(32768);
    const DWORD size = GetPrivateProfileSectionW(L"Effects.Values", section.data(), DWORD(section.size()), ini);
    effectsSettings.values.clear();
    for (const wchar_t* entry = section.data(); size && *entry; entry += std::wcslen(entry) + 1) {
        const std::string line = Utf8Of(entry);
        const size_t equals = line.find('=');
        if (equals == std::string::npos || line[0] == ';') continue;
        auto key = line.substr(0, equals);
        while (!key.empty() && key.back() == ' ') key.pop_back();
        auto value = line.substr(equals + 1);
        while (!value.empty() && value.front() == ' ') value.erase(value.begin());
        effectsSettings.values[key] = value;
    }
    Log("status stage=effects-settings enabled=%d before_fsr=%u after_fsr=%u far=%.0f replace_indirect=%d values=%u shaders=\"%s\"",
        effectsEnabled, unsigned(effectsBefore.effects.size()), unsigned(effectsAfter.effects.size()), effectsFarPlane,
        effectsReplaceIndirect,
        unsigned(effectsSettings.values.size()), fx_runtime::Utf8(effectsSettings.shaderDirectory).c_str());
}

bool effectsDepthProbe = true;

// This frame's depth for the effects, drawn once with the scene still bound; null when it cannot be drawn
IDirect3DTexture9* DrawEffectsDepth(IDirect3DDevice9* device, IDirect3DSurface9* source, const D3DSURFACE_DESC& desc,
    const fsr_live::Camera& camera)
{
    IDirect3DSurface9* bound = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &bound)) || !bound) return nullptr;
    const bool sceneBound = bound == source;
    IDirect3DSurface9_Release(bound);
    if (!sceneBound || !PrepareSceneFilter(device, desc) || !PrepareEffectsDepth(device, desc.Width, desc.Height)) return nullptr;
    D3DVIEWPORT9 previous{};
    if (FAILED(IDirect3DDevice9_GetViewport(device, &previous)) || FAILED(IDirect3DStateBlock9_Capture(cas.state))) return nullptr;
    // What the game left bound: further render targets (the packed depth may still be one of them) and sampler 1's
    // mip clamp and bias, which a 1-level texture read at level 0 does not survive. The probe logs them.
    IDirect3DSurface9* extraTargets[3]{};
    for (DWORD index = 1; index < 4; ++index) IDirect3DDevice9_GetRenderTarget(device, index, &extraTargets[index - 1]);
    DWORD maxMip = 0, lodBias = 0, addressW = 0;
    IDirect3DDevice9_GetSamplerState(device, 1, D3DSAMP_MAXMIPLEVEL, &maxMip);
    IDirect3DDevice9_GetSamplerState(device, 1, D3DSAMP_MIPMAPLODBIAS, &lodBias);
    IDirect3DDevice9_GetSamplerState(device, 1, D3DSAMP_ADDRESSW, &addressW);
    IDirect3DSurface9* packedSurface = nullptr;
    IDirect3DTexture9_GetSurfaceLevel(SceneDepth(), 0, &packedSurface);
    bool packedBound = false;
    for (auto* target : extraTargets) packedBound |= target && target == packedSurface;
    for (DWORD index = 1; index < 4; ++index) if (extraTargets[index - 1]) original.SetRenderTarget(device, index, nullptr);
    SetScenePassStates(device);
    BindSceneSampler(device, 1, reinterpret_cast<IDirect3DBaseTexture9*>(SceneDepth()), D3DTEXF_POINT, FALSE);
    IDirect3DDevice9_SetSamplerState(device, 1, D3DSAMP_MAXMIPLEVEL, 0);
    IDirect3DDevice9_SetSamplerState(device, 1, D3DSAMP_MIPMAPLODBIAS, 0);
    IDirect3DDevice9_SetSamplerState(device, 1, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
    const float constants[3][4] = {
        {1.0f / desc.Width, 1.0f / desc.Height, live.clipDepthScale, float(camera.zIntercept)},
        {},
        {float(camera.zFromW), 0, 0, effectsFarPlane},
    };
    IDirect3DDevice9_SetPixelShaderConstantF(device, 0, constants[0], 3);
    const HRESULT drawn = DrawScenePass(device, effectsDepth.shader, effectsDepth.surface, desc.Width, desc.Height);
    original.SetTexture(device, 1, nullptr);
    original.SetRenderTarget(device, 0, source);
    for (DWORD index = 1; index < 4; ++index) {
        if (!extraTargets[index - 1]) continue;
        original.SetRenderTarget(device, index, extraTargets[index - 1]);
        IDirect3DSurface9_Release(extraTargets[index - 1]);
    }
    IDirect3DStateBlock9_Apply(cas.state);
    IDirect3DDevice9_SetViewport(device, &previous);
    if (FAILED(drawn)) {
        if (packedSurface) IDirect3DSurface9_Release(packedSurface);
        static unsigned reported = 0;
        if (reported++ < 5) Log("error stage=effects-depth hresult=0x%08X", unsigned(drawn));
        return nullptr;
    }
    // Once per load (or on request): a few of the depth's values and the camera behind them, to check the encoding
    if (effectsDepthProbe) {
        effectsDepthProbe = false;
        IDirect3DSurface9* copy = nullptr;
        if (SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(device, desc.Width, desc.Height, D3DFMT_R32F, D3DPOOL_SYSTEMMEM,
                &copy, nullptr)) && SUCCEEDED(original.GetRenderTargetData(device, effectsDepth.surface, copy))) {
            D3DLOCKED_RECT locked{};
            if (SUCCEEDED(IDirect3DSurface9_LockRect(copy, &locked, nullptr, D3DLOCK_READONLY))) {
                char values[256]{};
                int used = 0;
                const float points[5][2] = {{0.5f, 0.5f}, {0.25f, 0.25f}, {0.75f, 0.25f}, {0.25f, 0.75f}, {0.75f, 0.75f}};
                for (const auto& point : points) {
                    const UINT x = UINT(point[0] * desc.Width), y = UINT(point[1] * desc.Height);
                    const float value = reinterpret_cast<const float*>(static_cast<const char*>(locked.pBits) + y * locked.Pitch)[x];
                    const double linear = value / (effectsFarPlane - value * (effectsFarPlane - 1.0));
                    used += std::snprintf(values + used, sizeof(values) - size_t(used), " %.6f(z=%.1f)", value, linear * effectsFarPlane);
                }
                IDirect3DSurface9_UnlockRect(copy);
                Log("status stage=effects-depth-probe scale=%g z_intercept=%g z_from_w=%g far=%.0f values:%s", live.clipDepthScale,
                    camera.zIntercept, camera.zFromW, effectsFarPlane, values);
            }
        } else {
            Log("error stage=effects-depth-probe");
        }
        if (copy) IDirect3DSurface9_Release(copy);
        // The packed depth itself at this moment, and what was bound around it
        D3DSURFACE_DESC packedDesc{};
        IDirect3DSurface9* packedCopy = nullptr;
        char packed[200]{};
        if (packedSurface && SUCCEEDED(IDirect3DSurface9_GetDesc(packedSurface, &packedDesc)) &&
            SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(device, packedDesc.Width, packedDesc.Height, packedDesc.Format,
                D3DPOOL_SYSTEMMEM, &packedCopy, nullptr)) &&
            SUCCEEDED(original.GetRenderTargetData(device, packedSurface, packedCopy))) {
            D3DLOCKED_RECT locked{};
            if (SUCCEEDED(IDirect3DSurface9_LockRect(packedCopy, &locked, nullptr, D3DLOCK_READONLY))) {
                int used = 0;
                const float points[3][2] = {{0.5f, 0.5f}, {0.25f, 0.25f}, {0.75f, 0.75f}};
                for (const auto& point : points) {
                    const UINT x = UINT(point[0] * packedDesc.Width), y = UINT(point[1] * packedDesc.Height);
                    const DWORD texel = reinterpret_cast<const DWORD*>(static_cast<const char*>(locked.pBits) + y * locked.Pitch)[x];
                    used += std::snprintf(packed + used, sizeof(packed) - size_t(used), " %08lX", static_cast<unsigned long>(texel));
                }
                IDirect3DSurface9_UnlockRect(packedCopy);
            }
        } else {
            std::snprintf(packed, sizeof(packed), " unreadable");
        }
        if (packedCopy) IDirect3DSurface9_Release(packedCopy);
        Log("status stage=effects-depth-probe copy=%d packed:%s packed_bound_as_target=%d extra_targets=%d%d%d max_mip=%lu lod_bias=%08lX "
            "address_w=%lu", live.sceneDepthFresh && live.sceneDepth, packed, packedBound, extraTargets[0] != nullptr, extraTargets[1] != nullptr,
            extraTargets[2] != nullptr, static_cast<unsigned long>(maxMip), static_cast<unsigned long>(lodBias),
            static_cast<unsigned long>(addressW));
    }
    if (packedSurface) IDirect3DSurface9_Release(packedSurface);
    return effectsDepth.texture;
}

// Loads the stage's runtime when needed; true when it is ready to run on target
bool PrepareEffectsStage(EffectsStage& stage, IDirect3DDevice9* device, IDirect3DSurface9* target, const fsr_live::Camera& camera)
{
    for (const auto& line : stage.host.TakeLog()) Log("status stage=effects %s %s", stage.name, line.c_str());
    if (!effectsEnabled || stage.effects.empty()) {
        if (stage.host.Current() != fx_effects::State::off) {
            stage.host.Unload();
            Log("status stage=effects %s unloaded", stage.name);
        }
        return false;
    }
    if (!stage.host.Init(device)) {
        Log("error stage=effects %s reason=\"%s\"", stage.name, stage.host.failure.c_str());
        stage.effects.clear();
        return false;
    }
    D3DSURFACE_DESC desc{};
    if (FAILED(IDirect3DSurface9_GetDesc(target, &desc))) return false;
    const auto state = stage.host.Current();
    if (state == fx_effects::State::failed && !stage.reload) return false;
    if (state == fx_effects::State::off || stage.reload ||
        (state == fx_effects::State::ready && (stage.host.Width() != desc.Width || stage.host.Height() != desc.Height))) {
        dxvk_bridge::GameImage image;
        if (!dxvk_bridge::GetGameImage(target, image)) {
            Log("error stage=effects %s reason=\"no DXVK image for the target\"", stage.name);
            stage.effects.clear();
            return false;
        }
        fx_runtime::Settings settings = effectsSettings;
        settings.effects = stage.effects;
        char value[32];
        std::snprintf(value, sizeof(value), "%.1f", effectsFarPlane);
        settings.definitions.emplace_back("RESHADE_DEPTH_INPUT_IS_REVERSED", "0");
        settings.definitions.emplace_back("RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN", "0");
        settings.definitions.emplace_back("RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", "0");
        settings.definitions.emplace_back("RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", value);
        const double fov = VerticalFieldOfView(camera);
        std::snprintf(value, sizeof(value), "%.2f", fov);
        if (!effectsFovDefinition.empty()) settings.definitions.emplace_back(effectsFovDefinition, value);
        Log("status stage=effects %s loading size=%ux%u format=%d fov=%.2f effects=%u values=%u", stage.name, desc.Width,
            desc.Height, int(image.info.format), fov, unsigned(settings.effects.size()), unsigned(settings.values.size()));
        stage.host.StartLoad(settings, desc.Width, desc.Height, image.info.format);
        effectsDepthProbe = true;
        stage.reload = false;
        stage.errors = 0;
        return false;
    }
    return state == fx_effects::State::ready;
}

void RunEffectsStage(EffectsStage& stage, IDirect3DSurface9* target, IDirect3DTexture9* depth)
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double ms = stage.lastFrame.QuadPart && live.frequency.QuadPart
        ? double(now.QuadPart - stage.lastFrame.QuadPart) * 1000.0 / double(live.frequency.QuadPart) : 16.6;
    stage.lastFrame = now;
    if (!stage.host.Run(target, depth, float(std::clamp(ms, 0.1, 250.0))) && stage.errors++ < 5)
        Log("error stage=effects-run %s reason=\"%s\"", stage.name, stage.host.failure.c_str());
}

// The effects of both lists: the first on the render-size scene now, before FSR; the second once FSR (or CAS) wrote its
// output, on that output (the real back buffer when upscaling)
fsr_live::Camera effectsCamera{};
IDirect3DTexture9* effectsFrameDepth = nullptr;

void ApplyEffects(IDirect3DDevice9* device, IDirect3DSurface9* source)
{
    effectsFrameDepth = nullptr;
    const bool any = effectsEnabled && (!effectsBefore.effects.empty() || !effectsAfter.effects.empty());
    bool cameraKnown = false;
    if (any && source && live.packedDepth && live.cameraSeen && std::isfinite(live.clipDepthScale) && live.clipDepthScale > 0) {
        try {
            effectsCamera = fsr_live::RecoverCamera(live.camera);
            cameraKnown = true;
        } catch (const std::runtime_error&) {
        }
    }
    D3DSURFACE_DESC desc{}, depthDesc{};
    if (cameraKnown && SUCCEEDED(IDirect3DSurface9_GetDesc(source, &desc)) &&
        SUCCEEDED(IDirect3DTexture9_GetLevelDesc(live.packedDepth, 0, &depthDesc)) && depthDesc.Width == desc.Width &&
        depthDesc.Height == desc.Height && depthDesc.Format == D3DFMT_A8R8G8B8)
        effectsFrameDepth = DrawEffectsDepth(device, source, desc, effectsCamera);
    if (!cameraKnown || !effectsFrameDepth) {
        // Unloading still happens when the effects were turned off
        if (!any) {
            PrepareEffectsStage(effectsBefore, device, source, effectsCamera);
            PrepareEffectsStage(effectsAfter, device, source, effectsCamera);
        }
        return;
    }
    if (PrepareEffectsStage(effectsBefore, device, source, effectsCamera)) RunEffectsStage(effectsBefore, source, effectsFrameDepth);
}

void ApplyEffectsAfterUpscale(IDirect3DDevice9* device, IDirect3DSurface9* source)
{
    if (!effectsEnabled || effectsAfter.effects.empty() || !effectsFrameDepth) {
        if (!effectsEnabled || effectsAfter.effects.empty()) PrepareEffectsStage(effectsAfter, device, source, effectsCamera);
        return;
    }
    // Upscaling: FSR wrote the real back buffer, the game's is the stand-in it rendered into
    const bool scaled = scale.active && device == scale.device && source == scale.standIn && LiveWroteOutput();
    IDirect3DSurface9* target = source;
    if (scaled && (FAILED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &target)) || !target)) return;
    if (PrepareEffectsStage(effectsAfter, device, target, effectsCamera)) {
        // The depth only where it matches the output's size
        D3DSURFACE_DESC desc{};
        const bool sameSize = SUCCEEDED(IDirect3DSurface9_GetDesc(target, &desc)) && desc.Width == effectsDepth.width &&
            desc.Height == effectsDepth.height;
        RunEffectsStage(effectsAfter, target, sameSize ? effectsFrameDepth : nullptr);
    }
    if (scaled) IDirect3DSurface9_Release(target);
}

// Our indirect light and AO step aside while the effects before FSR run
bool EffectsTakeOver()
{
    return effectsReplaceIndirect && effectsEnabled && effectsBefore.host.Current() == fx_effects::State::ready;
}

bool PrepareContactConstants(const LocalLightTransforms& light, IDirect3DTexture9* packedDepth, float clipDepthScale)
{
    D3DSURFACE_DESC depth{};
    if (FAILED(IDirect3DTexture9_GetLevelDesc(packedDepth, 0, &depth)) ||
        depth.Width != live.width || depth.Height != live.height || depth.Format != D3DFMT_A8R8G8B8 ||
        !std::isfinite(clipDepthScale) || clipDepthScale <= 0) return false;

    const auto camera = fsr_live::RecoverCamera(live.cameraSeen ? live.camera : light.matrices);
    contactViewProjection = camera.viewProjection;
    if (live.cameraSeen && live.jitter) {
        // LiveProbe reads the original camera before JitterDraw. Match the depth rendered with jitter.
        for (unsigned i = 0; i < 2; ++i)
            for (unsigned j = 0; j < 4; ++j) contactViewProjection[i][j] += live.jitterNdc[i] * contactViewProjection[3][j];
    }
    const auto clipToWorld = fsr_live::Inverse(contactViewProjection);
    contactConstants[0] = {1.0f / live.width, 1.0f / live.height, clipDepthScale, float(camera.zIntercept)};
    contactConstants[1][3] = float(camera.zFromW);
    for (std::size_t row = 0; row < 3; ++row) {
        const auto& inverse = clipToWorld[row];
        // Clip Z changes by zFromW times a change in W. The intercept cancels for a difference.
        contactConstants[row + 2] = {float(inverse[0]), float(inverse[1]), float(inverse[2] * camera.zFromW + inverse[3]), 0};
    }
    // Length, thickness, strength, steps; 12 units next to the light left untraced
    contactConstants[5] = {contactLength, 2.8f, contactStrength, 12.0f};
    contactConstants[4][3] = 12.0f;
    contactEyeKnown = false;
    if (std::abs(clipToWorld[3][2]) > 1e-12) {
        for (unsigned i = 0; i < 3; ++i) contactEye[i] = clipToWorld[i][2] / clipToWorld[3][2];
        contactEyeKnown = std::isfinite(contactEye[0]) && std::isfinite(contactEye[1]) && std::isfinite(contactEye[2]);
    }
    // The trace's step noise turns every frame while FSR accumulates frames, as Sikkmod's noise does
    contactConstants[2][3] = temporalNoiseEnabled && live.jitter ? temporal_noise::Offset(live.jitterIndex) : 0.0f;
    contactConstants[3][3] = live.jitter ? 1.0f / 1.5f : 1.0f / 3.0f;
    return true;
}

bool SameLightPosition(const std::array<float, 3>& a, const std::array<float, 3>& b)
{
    return std::abs(a[0] - b[0]) <= 1.0f && std::abs(a[1] - b[1]) <= 1.0f && std::abs(a[2] - b[2]) <= 1.0f;
}

bool SameRayTracedLight(const rt_link::Light& a, const std::array<float, 3>& position, float inverseRadius)
{
    return SameLightPosition({a.position[0], a.position[1], a.position[2]}, position) &&
        std::abs(a.inverseRadius - inverseRadius) <= inverseRadius * 0.01f;
}

rt_link::LightType RayTracedLightType(const shader_bytecode::Metadata& shader)
{
    return shader.spotSampler >= 0 ? rt_link::Spot : shader.cubeSampler >= 0 ? rt_link::Cube : rt_link::Point;
}

void GatherRayTracedLight(IDirect3DDevice9* device, const shader_bytecode::Metadata& shader,
    const LocalLightTransforms& transform, float inverseRadius)
{
    if (inverseRadius < 0.0001f) return;
    const auto& position = transform.world;
    const auto type = RayTracedLightType(shader);
    float source[4]{};
    rt_link::Light light{};
    std::copy(position.begin(), position.end(), light.position);
    light.inverseRadius = inverseRadius;
    light.type = type;
    if (ReadShaderConstant(device, shader.lightColor, source) &&
        std::isfinite(source[0]) && std::isfinite(source[1]) && std::isfinite(source[2])) {
        const float scale = std::max({1.0f, source[0], source[1], source[2]});
        for (unsigned i = 0; i < 3; ++i) {
            const float value = std::max(source[i], 0.0f) / scale;
            light.color[i] = shader.lightColorLinear ? std::max(source[i], 0.0f) :
                scale * (value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f));
        }
    }
    const auto existing = std::find_if(rtFrameLights.begin(), rtFrameLights.end(), [&](const auto& candidate) {
        return candidate.type == type && SameRayTracedLight(candidate, position, inverseRadius);
    });
    if (existing != rtFrameLights.end() && (type == rt_link::Point || existing->texture || (!rtLampLight && !(rtEffects & 16)))) {
        for (unsigned i = 0; i < 3; ++i) existing->color[i] = std::max(existing->color[i], light.color[i]);
        return;
    }

    if ((rtLampLight || (rtEffects & 16)) && type != rt_link::Point) {
        const int projector = type == rt_link::Spot ? transform.spotProjection : transform.cubeProjection;
        const unsigned rows = type == rt_link::Spot ? 4 : 3;
        if (projector >= 0) try {
            fsr_live::Matrix objectToWorld{};
            objectToWorld[3][3] = 1;
            for (unsigned i = 0; i < 3; ++i)
                for (unsigned j = 0; j < 4; ++j) objectToWorld[i][j] = transform.matrices.objectToWorld[i][j];
            const auto worldToObject = fsr_live::Inverse(objectToWorld);
            float native[4][4]{};
            if (SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, projector, native[0], rows))) {
                fsr_live::Matrix projection{};
                for (unsigned i = 0; i < rows; ++i)
                    for (unsigned j = 0; j < 4; ++j) projection[i][j] = native[i][j];
                const auto worldToProjector = fsr_live::Multiply(projection, worldToObject);
                for (unsigned i = 0; i < rows; ++i)
                    for (unsigned j = 0; j < 4; ++j) light.projection[i][j] = static_cast<float>(worldToProjector[i][j]);
                float nearCoefficients[4]{};
                if (type == rt_link::Spot && transform.spotNear >= 0 &&
                    SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, transform.spotNear, nearCoefficients, 1))) {
                    for (unsigned j = 0; j < 4; ++j)
                        for (unsigned i = 0; i < 4; ++i)
                            light.nearPlane[j] += nearCoefficients[i] * static_cast<float>(worldToObject[i][j]);
                }
                light.texture = ReadRtTexture(device, type == rt_link::Spot ? shader.spotSampler : shader.cubeSampler);
            }
        } catch (const std::runtime_error&) {
        }
    }
    if (existing == rtFrameLights.end()) {
        if (rtFrameLights.size() < 128) rtFrameLights.push_back(light);
    } else {
        for (unsigned i = 0; i < 3; ++i) light.color[i] = std::max(existing->color[i], light.color[i]);
        *existing = light;
    }
}

ContactDraw::ContactDraw(IDirect3DDevice9* device)
{
    auto* depth = live.packedDepth ? live.packedDepth : contactDepthFallback;
    const bool wantsLamps = rtEnabled && LiveActive() && (rtLampShadows || rtLampLight || rtBounce || rtView == 4 || (rtEffects & 48));
    if ((!wantsLamps && ((!contactEnabled && !flashlightShadows) || !depth || live.sceneCopied)) || live.evaluated) return;
    IDirect3DPixelShader9* pixel = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &pixel)) || !pixel) return;
    // LookupShader takes the returned reference. The device keeps this shader alive until the draw override.
    const auto metadata = LookupShader(pixel);
    if (!metadata.hash || metadata.inverseLightRadius < 0) return;

    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    if (!mainScene) return;

    DWORD blend = 0, src = 0, dst = 0, op = 0;
    if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend)) || !blend ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_SRCBLEND, &src)) ||
        (src != D3DBLEND_DESTALPHA && src != D3DBLEND_ONE && src != D3DBLEND_SRCALPHA) ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_DESTBLEND, &dst)) || dst != D3DBLEND_ONE ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_BLENDOP, &op)) || op != D3DBLENDOP_ADD) return;

    float inverseRadius[4]{};
    if (!ReadShaderConstant(device, metadata.inverseLightRadius, inverseRadius) ||
        !std::isfinite(inverseRadius[0]) || inverseRadius[0] <= 0.0f) return;
    LocalLightTransforms light;
    if (!ReadLocalLightTransforms(device, light)) return;
    if (wantsLamps) GatherRayTracedLight(device, metadata, light, inverseRadius[0]);
    auto* atlas = RtShadowsToApply();
    unsigned channel = 0;
    if (atlas) {
        const auto type = RayTracedLightType(metadata);
        for (; channel < rtShadowLightCount; ++channel)
            if (rtShadowLights[channel].type == type && SameRayTracedLight(rtShadowLights[channel], light.world, inverseRadius[0])) break;
        // The shadows were traced for the last frame's lamps: a swinging lamp moved on since (tens of units a frame at
        // 17 fps), missed the 1-unit match and lost its shadow except at the slow ends of the swing. Then the nearest
        // of the same radius within 96 units, a frame behind
        if (channel == rtShadowLightCount) {
            float best = 96.0f * 96.0f;
            for (unsigned i = 0; i < rtShadowLightCount; ++i) {
                const auto& candidate = rtShadowLights[i];
                if (candidate.type != type || std::abs(candidate.inverseRadius - inverseRadius[0]) > inverseRadius[0] * 0.01f) continue;
                float distance = 0;
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const float offset = candidate.position[axis] - light.world[axis];
                    distance += offset * offset;
                }
                if (distance < best) {
                    best = distance;
                    channel = i;
                }
            }
        }
        if (channel == rtShadowLightCount) atlas = nullptr;
    }
    if (!depth || (!atlas && ((!contactEnabled && !flashlightShadows) || live.sceneCopied))) return;
    if (!atlas && contactTarget != live_server::AllContactLights) {
        const auto position = live_server::UnpackLightPosition(contactTarget);
        if (!SameLightPosition(light.world, {float(position[0]), float(position[1]), float(position[2])})) return;
    }

    if (!contactConstantsReady) {
        try {
            contactConstantsReady = PrepareContactConstants(light, depth, live.packedDepth ? live.clipDepthScale : contactDepthFallbackScale);
        } catch (const std::runtime_error&) {
            return;
        }
        if (!contactConstantsReady) return;
    }

    // The flashlight shines from next to the eye: its traced shadow map would trail it (b33ee44 gives it none), and
    // nearly everything that shadows its beam as seen from the eye is on screen, so the depth tells it well
    bool flashlight = false;
    if (flashlightShadows && contactEyeKnown) {
        double distance = 0;
        for (unsigned axis = 0; axis < 3; ++axis) distance += (light.world[axis] - contactEye[axis]) * (light.world[axis] - contactEye[axis]);
        flashlight = distance < double(FlashlightReach) * FlashlightReach;
    }
    if (flashlight) atlas = nullptr;

    // A first-person item may use a different projection on the same target. Its clip-space light
    // would not line up with the scene depth. Test the transform before sharing this frame's camera.
    const float tolerance = std::max(0.15f, std::abs(light.clip[3]) * 0.002f);
    constexpr std::array<unsigned, 3> ClipComponents{0, 1, 3};
    for (unsigned i = 0; i < ClipComponents.size(); ++i) {
        const auto j = ClipComponents[i];
        const auto& row = contactViewProjection[j];
        const double projected = row[0] * light.world[0] + row[1] * light.world[1] + row[2] * light.world[2] + row[3];
        if (std::abs(projected - light.clip[j]) > tolerance) return;
        contactConstants[1][i] = light.clip[j];
    }

    HRESULT result = S_OK;
    if (atlas) {
        auto* patched = lampShadowShaders.Get(device, pixel, metadata.hash, result);
        if (captureBackBuffer)
            Log("lamp-shadow-material shader=0x%016llX channel=%u linked=%d world=%.1f,%.1f,%.1f",
                static_cast<unsigned long long>(metadata.hash), channel, patched != nullptr,
                light.world[0], light.world[1], light.world[2]);
        if (patched) {
            auto constants = contactConstants;
            constants[0][2] *= 255.0f / 256.0f;
            const auto& tracedLight = rtShadowLights[channel];
            // Cube face lookup and the stored radial depths must use the same origin and radius as the atlas build.
            for (unsigned i = 0; i < ClipComponents.size(); ++i) {
                const auto& row = contactViewProjection[ClipComponents[i]];
                constants[1][i] = static_cast<float>(row[0] * tracedLight.position[0] + row[1] * tracedLight.position[1] +
                    row[2] * tracedLight.position[2] + row[3]);
            }
            constants[5] = {tracedLight.inverseRadius, float(channel), float(rt_link::ShadowFaceSize), 1.0f};
            if (binding_.Apply(device, pixel, patched, depth, constants, atlas)) {
                static bool reported = false;
                if (!reported) {
                    Log("status stage=rt-lamp-shadow-active channel=%u shader=0x%016llX", channel,
                        static_cast<unsigned long long>(metadata.hash));
                    reported = true;
                }
            }
            return;
        }
        if (!contactEnabled || live.sceneCopied || contactTarget != live_server::AllContactLights) return;
    }
    if (!flashlight && !contactEnabled) return;
    auto* patched = contactShaders.Get(device, pixel, metadata.hash, result);
    if (!patched) {
        if (FAILED(result)) Log("status stage=contact-shadow-shader-skipped shader=0x%016llX hresult=0x%08X",
            static_cast<unsigned long long>(metadata.hash), unsigned(result));
        return;
    }
    auto constants = contactConstants;
    if (flashlight) {
        // All the way to it, leaving out the 48 units next to it (the arms and weapon in hand, whose shadow the game
        // casts), in twice the steps, thick enough for steps this far apart
        constants[5] = {4000.0f, 24.0f, contactStrength, 24.0f};
        constants[4][3] = 48.0f;
        static bool reported = false;
        if (!reported) {
            Log("status stage=flashlight-shadows-active shader=0x%016llX", static_cast<unsigned long long>(metadata.hash));
            reported = true;
        }
    }
    if (!binding_.Apply(device, pixel, patched, depth, constants)) {
        if (!contactBindingError) Log("error stage=contact-shadow-bind");
        contactBindingError = true;
        return;
    }
    ++contactShadowDraws;
    const auto end = contactSources.begin() + contactSourceCount;
    if (end != contactSources.end() && std::none_of(contactSources.begin(), end, [&](const auto& position) {
        return SameLightPosition(light.world, position);
    })) contactSources[contactSourceCount++] = light.world;
    if (!contactReported) {
        Log("status stage=contact-shadow-active shader=0x%016llX world=%.3f,%.3f,%.3f",
            static_cast<unsigned long long>(metadata.hash), light.world[0], light.world[1], light.world[2]);
        contactReported = true;
    }
}

std::string ShaderCtabNames(IDirect3DPixelShader9* shader)
{
    UINT size = 0;
    if (!shader || FAILED(IDirect3DPixelShader9_GetFunction(shader, nullptr, &size)) || size < 32 || size > 65536 || (size % 4))
        return {};
    std::vector<DWORD> code(size / 4);
    if (FAILED(IDirect3DPixelShader9_GetFunction(shader, code.data(), &size))) return {};
    std::string out;
    for (std::size_t i = 1; i + 1 < code.size();) {
        const DWORD opcode = code[i] & 0xffffu;
        if (opcode == D3DSIO_COMMENT) {
            const std::size_t words = (code[i] >> 16) & 0x7fffu;
            if (i + 1 + words > code.size()) break;
            if (words > 8 && code[i + 1] == 0x42415443u) { // CTAB
                const auto* table = reinterpret_cast<const char*>(code.data() + i + 2);
                const std::size_t bytes = (words - 1) * 4;
                std::uint32_t count = 0, offset = 0;
                std::memcpy(&count, table + 12, 4);
                std::memcpy(&offset, table + 16, 4);
                if (offset >= 28 && offset <= bytes) {
                    const std::uint32_t maxCount = std::uint32_t((bytes - offset) / 20);
                    for (std::uint32_t k = 0; k < std::min(count, maxCount); ++k) {
                        std::uint32_t nameOff = 0;
                        std::memcpy(&nameOff, table + offset + k * 20, 4);
                        if (nameOff < bytes && std::memchr(table + nameOff, '\0', bytes - nameOff)) {
                            if (!out.empty()) out += ',';
                            out += table + nameOff;
                            if (out.size() > 160) break;
                        }
                    }
                }
            }
            i += 1 + words;
            continue;
        }
        const auto len = shader_bytecode::TokenLength(std::span<const DWORD>(code), i);
        if (!len) break;
        i += len;
    }
    return out;
}

void LogSkyProbeDraw(IDirect3DDevice9* device, unsigned idx, IDirect3DPixelShader9* pixel,
    const shader_bytecode::Metadata& pm, const shader_bytecode::Metadata& vm)
{
    DWORD blend = 0, src = 0, dst = 0, zen = 0, zwrite = 0, zfunc = 0;
    IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend);
    IDirect3DDevice9_GetRenderState(device, D3DRS_SRCBLEND, &src);
    IDirect3DDevice9_GetRenderState(device, D3DRS_DESTBLEND, &dst);
    IDirect3DDevice9_GetRenderState(device, D3DRS_ZENABLE, &zen);
    IDirect3DDevice9_GetRenderState(device, D3DRS_ZWRITEENABLE, &zwrite);
    IDirect3DDevice9_GetRenderState(device, D3DRS_ZFUNC, &zfunc);
    float m0[4]{};
    if (vm.objectToClip >= 0) IDirect3DDevice9_GetVertexShaderConstantF(device, vm.objectToClip, m0, 1);
    const std::string ctab = ShaderCtabNames(pixel);
    Log("status stage=sky-probe idx=%u ps=0x%016llX vs=0x%016llX blend=%lu(%lu,%lu) z=%lu/%lu/%lu sky=%d/%d "
        "m0=%.4f,%.4f,%.4f,%.4f ctab=%s",
        idx, static_cast<unsigned long long>(pm.hash), static_cast<unsigned long long>(vm.hash),
        static_cast<unsigned long>(blend), static_cast<unsigned long>(src), static_cast<unsigned long>(dst),
        static_cast<unsigned long>(zen), static_cast<unsigned long>(zwrite), static_cast<unsigned long>(zfunc),
        pm.sky ? 1 : 0, pm.skybox ? 1 : 0, m0[0], m0[1], m0[2], m0[3], ctab.c_str());
}

CloudDraw::CloudDraw(IDirect3DDevice9* device)
{
    if (live.evaluated) return;
    IDirect3DPixelShader9* pixel = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &pixel)) || !pixel) return;
    UseShaderTable(device);
    const auto& metadata = LookupShader(pixel);
    const std::uint64_t hash = metadata.hash;
    const bool isSky = shader_bytecode::IsSkyMaterial(metadata);
    const bool isFlatCloud = metadata.controlMap && metadata.diffuseSampler >= 0 && metadata.samplerCount == 2;
    const bool checkSkip = skyCloudSkipWindow > 0 || (isFlatCloud && backbufferDrawsThisFrame < 12);
    if (!isSky && !skyProbeFrame && skyProbeRemaining == 0 && !checkSkip && backbufferDrawsThisFrame >= 12) return;
    if (!LiveBackBuffer(device)) return;

    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    if (!mainScene) return;
    ++backbufferDrawsThisFrame;
    if (!isSky && !skyProbeFrame && skyProbeRemaining == 0 && !checkSkip) return;

    IDirect3DVertexShader9* vertex = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &vertex)) || !vertex) return;
    const auto& vm = LookupShader(vertex);
    if (skyProbeFrame || (isSky && !skyProbeAutoDone)) {
        skyProbeFrame = false;
        skyProbeAutoDone = true;
        skyProbeRemaining = 24;
    }
    if (skyProbeRemaining > 0) {
        LogSkyProbeDraw(device, 24 - skyProbeRemaining, pixel, metadata, vm);
        --skyProbeRemaining;
    }
    const bool enabledNow = cloudsEnabled && cloudCoverage > 0.0f && cloudOpacity > 0.0f;
    if (!isSky) {
        if (skyCloudSkipWindow > 0) --skyCloudSkipWindow;
        if (enabledNow && isFlatCloud && checkSkip) {
            DWORD blend = 0, zwrite = 1;
            IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend);
            IDirect3DDevice9_GetRenderState(device, D3DRS_ZWRITEENABLE, &zwrite);
            if (blend && !zwrite) {
                if (skyCloudsDrawnThisFrame) {
                    skip_ = true;
                    return;
                }
                // Starry sky levels draw the sky dome via diffuse.fx followed by alpha-blended flat cloud layers
                // (sControlMapSampler + sDiffuseMapSampler). Replace the first flat cloud layer with our volumetric
                // cloud overlay and skip the remaining flat layers.
                const int transform = vm.objectToClip;
                float clip[4][4]{};
                D3DVIEWPORT9 viewport{};
                if (transform >= 0 && SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, transform, clip[0], 4)) &&
                    SUCCEEDED(IDirect3DDevice9_GetViewport(device, &viewport))) {
                    volumetric_clouds::Constants constants{};
                    if (volumetric_clouds::ProjectRays(clip, viewport, constants)) {
                        static const ULONGLONG start = GetTickCount64();
                        const float seconds = cloudFrameTime > start ? float(double(cloudFrameTime - start) * 0.001) : 0.0f;
                        rtSkySeconds = seconds;
                        constants[3] = {4200.0f + seconds * 35.0f, cloudCoverage, cloudOpacity, 0.53f + seconds * 0.0015f};
                        DWORD srgbWrite = 0;
                        IDirect3DDevice9_GetRenderState(device, D3DRS_SRGBWRITEENABLE, &srgbWrite);
                        constants[0][3] = srgbWrite ? 1.0f : 0.0f;
                        constants[1][3] = 1.0f; // overlay mode (straight alpha over starry sky dome)
                        constants[2][3] = float(cloudFrameIndex & 63u);
                        HRESULT result = S_OK;
                        auto* overlay = cloudResources.GetOverlay(device, result);
                        if (overlay && binding_.Apply(device, original, pixel, overlay, cloudResources, constants)) {
                            skyCloudsDrawnThisFrame = true;
                            skyCloudSkipWindow = 8;
                            static bool reportedOverlay = false;
                            if (!reportedOverlay) {
                                reportedOverlay = true;
                                Log("status stage=volumetric-clouds-overlay shader=0x%016llX", static_cast<unsigned long long>(hash));
                            }
                        }
                    }
                }
            }
        }
        return;
    }
    if (!enabledNow || skyCloudsDrawnThisFrame) return;

    const int transform = vm.objectToClip;
    float clip[4][4]{};
    D3DVIEWPORT9 viewport{};
    if (transform < 0 || FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, transform, clip[0], 4)) ||
        FAILED(IDirect3DDevice9_GetViewport(device, &viewport))) return;

    volumetric_clouds::Constants constants{};
    // Read the matrix while JitterDraw is active so the cloud samples undergo FSR's projection shift too.
    if (!volumetric_clouds::ProjectRays(clip, viewport, constants)) return;
    static const ULONGLONG start = GetTickCount64();
    const float seconds = cloudFrameTime > start ? float(double(cloudFrameTime - start) * 0.001) : 0.0f;
    rtSkySeconds = seconds;
    constants[3] = {4200.0f + seconds * 35.0f, cloudCoverage, cloudOpacity, 0.53f + seconds * 0.0015f};
    const bool cube = shader_bytecode::IsSkyboxMaterial(metadata);
    DWORD srgbWrite = 0;
    IDirect3DDevice9_GetRenderState(device, D3DRS_SRGBWRITEENABLE, &srgbWrite);
    constants[0][3] = srgbWrite ? 1.0f : 0.0f;
    constants[2][3] = float(cloudFrameIndex & 63u);
    HRESULT result = S_OK;
    auto* patched = cloudResources.Get(device, pixel, cube, result);
    if (!patched) {
        if (FAILED(result)) Log("error stage=volumetric-clouds-init shader=0x%016llX hresult=0x%08X",
            static_cast<unsigned long long>(hash), unsigned(result));
        return;
    }
    static std::array<bool, 2> reported{};
    if (binding_.Apply(device, original, pixel, patched, cloudResources, constants)) {
        skyCloudsDrawnThisFrame = true;
        skyCloudSkipWindow = 8;
        if (!reported[cube]) {
            reported[cube] = true;
            Log("status stage=volumetric-clouds-active shader=0x%016llX", static_cast<unsigned long long>(hash));
        }
    }
}

// The sub-pixel shift on one scene draw into a target of the render size, before the scene ends: added to
// the first two rows of a perspective mObjectToClip (so no full-screen pass) or to a
// fixed-function scene projection, and taken back after the draw
JitterDraw::JitterDraw(IDirect3DDevice9* device)
{
    if (!live.jitter || !live.width || !LiveActive()) return;
    if (live.evaluated) {
        AfterCopy(device);
        return;
    }
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    const bool mainScene = target == live.backBuffer;
    D3DSURFACE_DESC desc{};
    const HRESULT described = IDirect3DSurface9_GetDesc(target, &desc);
    IDirect3DSurface9_Release(target);
    if (FAILED(described) || desc.Width != live.width || desc.Height != live.height) return;

    IDirect3DVertexShader9* vertexShader = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &vertexShader))) return;
    if (vertexShader) {
        // LookupShader takes over the reference; the device keeps the shader alive through the draw
        const auto& vertex = LookupShader(vertexShader);
        DWORD depthTest = 0;
        IDirect3DDevice9_GetRenderState(device, D3DRS_ZENABLE, &depthTest);
        if (vertex.objectToClip < 0) {
            // The game's own decal shaders (blood on bodies) name no transform: shift their position output instead
            if (!depthTest || !Patch(device, vertexShader, vertex.hash)) Unjittered(device, vertex.hash);
            return;
        }
        if (FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, vertex.objectToClip, &saved_[0][0], 4))) return;
        // A w that does not depend on the position is a full-screen or screen-space pass, unless it tests the scene's
        // depth: then it lies on the shifted geometry like every decal. Sikkmod's depth pass has mObjectToClip without
        // mObjectToWorld and must move with the rest, or every later pass that tests against its depth misses by the
        // frame's shift
        if (!depthTest && saved_[3][0] == 0.0f && saved_[3][1] == 0.0f && saved_[3][2] == 0.0f) {
            Unjittered(device, vertex.hash);
            return;
        }
        float shifted[4][4];
        std::memcpy(shifted, saved_, sizeof(shifted));
        for (unsigned i = 0; i < 4; ++i) {
            shifted[0][i] += live.jitterNdc[0] * saved_[3][i];
            shifted[1][i] += live.jitterNdc[1] * saved_[3][i];
        }
        if (SUCCEEDED(IDirect3DDevice9_SetVertexShaderConstantF(device, vertex.objectToClip, &shifted[0][0], 4))) {
            device_ = device;
            register_ = vertex.objectToClip;
            ++live.jitteredDraws;
        }
        return;
    }

    DWORD fvf = 0, depthTest = 0;
    D3DMATRIX projection{};
    if (FAILED(IDirect3DDevice9_GetFVF(device, &fvf)) ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ZENABLE, &depthTest))) return;
    if ((fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW) {
        // Screen-space vertices cannot take the shift from a transform. Name the ones that test the scene's depth.
        if (depthTest) Unjittered(device, 0, true);
        return;
    }
    if (FAILED(IDirect3DDevice9_GetTransform(device, D3DTS_PROJECTION, &projection))) return;
    // Every fixed-function draw that tests the scene's depth lies on the jittered geometry, whatever its projection:
    // decals and blood on bodies are drawn with a parallel one over vertices already in clip space. Without the same
    // shift they miss the depth they were made for on most frames. Only depth-free parallel draws are screen passes.
    const bool perspective = projection.m[3][3] == 0.0f && projection.m[2][3] != 0.0f;
    if (!perspective && !depthTest) {
        Unjittered(device, 0, false);
        return;
    }
    projection_ = projection;
    for (unsigned row = 0; row < 4; ++row) {
        projection.m[row][0] += live.jitterNdc[0] * projection.m[row][3];
        projection.m[row][1] += live.jitterNdc[1] * projection.m[row][3];
    }
    if (SUCCEEDED(IDirect3DDevice9_SetTransform(device, D3DTS_PROJECTION, &projection))) {
        device_ = device;
        fixedFunction_ = true;
        ++live.jitteredDraws;
        if (!perspective && !live.reportedDecalJitter) {
            live.reportedDecalJitter = true;
            Log("status stage=fsr-parallel-jitter mainScene=%d", int(mainScene));
        }
    }
}

JitterDraw::~JitterDraw()
{
    if (!device_) return;
    if (shader_) {
        IDirect3DDevice9_SetVertexShader(device_, shader_);
        IDirect3DDevice9_SetVertexShaderConstantF(device_, constant_, savedConstant_, 1);
    } else if (fixedFunction_) {
        IDirect3DDevice9_SetTransform(device_, D3DTS_PROJECTION, &projection_);
    } else {
        IDirect3DDevice9_SetVertexShaderConstantF(device_, register_, &saved_[0][0], 4);
    }
}


// The shader's copy that shifts its position output, with the shift in a constant the shader does not use
bool JitterDraw::Patch(IDirect3DDevice9* device, IDirect3DVertexShader9* shader, std::uint64_t hash)
{
    if (!hash) return false;
    const auto& patched = vertexJitterShaders.Get(device, shader, hash);
    if (!patched.shader) {
        DescribeDraw(device, hash, live.unpatchedVertexShaders, "fsr-vertex-jitter-skipped");
        return false;
    }
    const float shift[4] = {live.jitterNdc[0], live.jitterNdc[1], 0.0f, 0.0f};
    if (FAILED(IDirect3DDevice9_GetVertexShaderConstantF(device, patched.constant, savedConstant_, 1)) ||
        FAILED(IDirect3DDevice9_SetVertexShaderConstantF(device, patched.constant, shift, 1))) return false;
    if (FAILED(IDirect3DDevice9_SetVertexShader(device, patched.shader))) {
        IDirect3DDevice9_SetVertexShaderConstantF(device, patched.constant, savedConstant_, 1);
        return false;
    }
    device_ = device;
    shader_ = shader;
    constant_ = patched.constant;
    ++live.jitteredDraws;
    if (!live.reportedVertexJitter) {
        live.reportedVertexJitter = true;
        Log("status stage=fsr-vertex-jitter shader=0x%016llX constant=c%lu", static_cast<unsigned long long>(hash),
            static_cast<unsigned long>(patched.constant));
    }
    return true;
}


void JitterDraw::Unjittered(IDirect3DDevice9* device, std::uint64_t shader, bool screenSpace)
{
    ++live.unjitteredDraws;
    DescribeDraw(device, shader, live.unjitteredShaders, "fsr-unjittered", screenSpace);
}

// A depth-tested draw after FSR took the scene: it tests against this frame's shifted depth while the picture under it
// is FSR's, which stays in place
void JitterDraw::AfterCopy(IDirect3DDevice9* device)
{
    DWORD depth = 0;
    if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ZENABLE, &depth)) || !depth) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return;
    D3DSURFACE_DESC desc{};
    const HRESULT described = IDirect3DSurface9_GetDesc(target, &desc);
    IDirect3DSurface9_Release(target);
    if (FAILED(described) || desc.Width != live.width || desc.Height != live.height) return;
    std::uint64_t hash = 0;
    IDirect3DVertexShader9* vertexShader = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetVertexShader(device, &vertexShader)) && vertexShader) {
        hash = LookupShader(vertexShader).hash;
    }
    ++live.afterCopyDraws;
    DescribeDraw(device, hash, live.afterCopyShaders, "fsr-after-copy");
}

template <std::size_t N>
void DescribeDraw(IDirect3DDevice9* device, std::uint64_t shader, std::array<std::uint64_t, N>& logged, const char* stage,
    bool screenSpace)
{
    // Each pair of shaders once: fixed-function draws all have vertex shader 0 and differ in their pixel shaders
    std::uint64_t pixelHash = 0;
    IDirect3DPixelShader9* pixelShader = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetPixelShader(device, &pixelShader)) && pixelShader) {
        pixelHash = LookupShader(pixelShader).hash;
    }
    const std::uint64_t key = (shader ^ (pixelHash * 0x9e3779b97f4a7c15ull) ^ std::uint64_t(screenSpace)) | 1;
    for (auto& known : logged) {
        if (known == key) return;
        if (known) continue;
        known = key;

        // What the draw is: its pixel shader, blending, depth and stencil, and the vertex shader's float constants
        DWORD state[9]{};
        const D3DRENDERSTATETYPE states[9] = {D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_ZENABLE,
            D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_STENCILENABLE, D3DRS_COLORWRITEENABLE, D3DRS_ALPHATESTENABLE};
        for (unsigned i = 0; i < 9; ++i) IDirect3DDevice9_GetRenderState(device, states[i], &state[i]);

        char constants[512] = "";
        IDirect3DVertexShader9* vertexShader = nullptr;
        if (shader && SUCCEEDED(IDirect3DDevice9_GetVertexShader(device, &vertexShader)) && vertexShader) {
            static std::array<std::uint32_t, 16 * 1024> tokens;
            UINT bytes = 0;
            if (SUCCEEDED(IDirect3DVertexShader9_GetFunction(vertexShader, nullptr, &bytes)) && bytes &&
                bytes <= sizeof(tokens) && bytes % sizeof(tokens[0]) == 0 &&
                SUCCEEDED(IDirect3DVertexShader9_GetFunction(vertexShader, tokens.data(), &bytes))) {
                std::size_t used = 0;
                shader_bytecode::ForEachConstant(std::span(tokens).first(bytes / sizeof(tokens[0])),
                    [&](const char* name, unsigned set, unsigned slot, unsigned count) {
                        if (set != 2 || used >= sizeof(constants)) return;
                        const int written = std::snprintf(constants + used, sizeof(constants) - used, "%s%s:c%u+%u",
                            used ? "," : "", name, slot, count);
                        if (written > 0) used = std::min(sizeof(constants) - 1, used + static_cast<std::size_t>(written));
                    });
            }
            IDirect3DVertexShader9_Release(vertexShader);
        }
        Log("status stage=%s vertex_shader=0x%016llX%s%s pixel_shader=0x%016llX blend=%lu src=%lu dst=%lu "
            "z=%lu zwrite=%lu zfunc=%lu stencil=%lu colorwrite=0x%lX alphatest=%lu constants=%s",
            stage, static_cast<unsigned long long>(shader), shader ? "" : " fixed_function=1", screenSpace ? " xyzrhw=1" : "",
            static_cast<unsigned long long>(pixelHash), state[0], state[1], state[2], state[3], state[4], state[5], state[6],
            state[7], state[8], constants[0] ? constants : "-");
        return;
    }
}

void LiveFail(const char* stage, const char* reason, long code, const char* message = "")
{
    Log("error stage=fsr-%s reason=%s code=%ld message=\"%s\"", stage, reason ? reason : "unknown", code, message);
    live.failed = true;
    live_server::fsrState.store(2, std::memory_order_relaxed);
    // A copy of the output may wait for a fence value the helper will not signal any more
    if (live.bridge && live.value) live.bridge->SignalFromCpu(live.value);
    live.helper.Stop();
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

void EndContactShadowFrame(bool togglePressed)
{
    int requested = live_server::contactShadowRequest.exchange(-1, std::memory_order_relaxed);
    const auto selected = live_server::contactLightRequest.exchange(0, std::memory_order_relaxed);
    if (selected && selected != contactTarget) {
        contactTarget = selected;
        live_server::contactLightPosition.store(selected, std::memory_order_relaxed);
        contactReported = false;
        contactShadowDraws = 0;
        contactSourceCount = 0;
        live.reset = true;
        if (selected == live_server::AllContactLights) Log("status stage=contact-shadow-target mode=automatic");
        else {
            const auto position = live_server::UnpackLightPosition(selected);
            Log("status stage=contact-shadow-target world=%d,%d,%d", position[0], position[1], position[2]);
        }
    }
    if (const int flash = live_server::flashlightShadowRequest.exchange(-1, std::memory_order_relaxed);
        flash >= 0 && bool(flash) != flashlightShadows) {
        flashlightShadows = flash != 0;
        Log("status stage=flashlight-shadows enabled=%d", flashlightShadows);
    }
    if (togglePressed) requested = contactEnabled ? 0 : 1;
    if (requested >= 0 && bool(requested) != contactEnabled) {
        contactEnabled = requested != 0;
        contactReported = false;
        contactShadowDraws = 0;
        contactSourceCount = 0;
        live.reset = true;
        Log("status stage=contact-shadows enabled=%d", contactEnabled);
    }
    live_server::contactShadowStatus.store((std::uint64_t(contactSourceCount) << 33) |
        (std::uint64_t(contactShadowDraws) << 1) | unsigned(contactEnabled), std::memory_order_relaxed);
    contactShadowDraws = 0;
    contactSourceCount = 0;
}

void EndLightingFrame()
{
    const int indirect = live_server::indirectLightRequest.exchange(-1, std::memory_order_relaxed);
    const int reflection = live_server::reflectionFilterRequest.exchange(-1, std::memory_order_relaxed);
    if (indirect >= 0 && bool(indirect) != indirectLightEnabled) {
        indirectLightEnabled = bool(indirect);
        live.reset = true;
        Log("status stage=indirect-light enabled=%d", indirectLightEnabled);
    }
    if (reflection >= 0 && bool(reflection) != reflectionFilterEnabled) {
        reflectionFilterEnabled = bool(reflection);
        live.reset = true;
        Log("status stage=reflection-filter enabled=%d", reflectionFilterEnabled);
    }
    const auto toggle = [](std::atomic<int>& request, bool& value, const char* name) {
        const int wanted = request.exchange(-1, std::memory_order_relaxed);
        if (wanted < 0 || bool(wanted) == value) return;
        value = wanted != 0;
        live.reset = true;
        Log("status stage=%s enabled=%d", name, value);
    };
    toggle(live_server::occlusionRequest, occlusionEnabled, "ambient-occlusion");
    toggle(live_server::indirectRaysRequest, indirectRays, "indirect-rays");
    if (const int wanted = live_server::effectsRequest.exchange(-1, std::memory_order_relaxed); wanted >= 0) {
        // A reload reads [Effects] and [Effects.Values] again (values set live are replaced by the ini's)
        wchar_t ini[MAX_PATH];
        if (wanted == 2 && SiblingPath(pluginModule, L"FEAR.RenderDiagnostics.ini", ini)) ReadEffectsSettings(ini);
        effectsEnabled = wanted != 0;
        effectsBefore.reload = effectsAfter.reload = wanted == 2;
        Log("status stage=effects enabled=%d reload=%d", effectsEnabled, wanted == 2);
    }
    if (live_server::effectsListReady.load(std::memory_order_acquire)) {
        AcquireSRWLockShared(&live_server::effectsValueLock);
        const int which = live_server::effectsListStage;
        const std::string list = live_server::effectsListText;
        ReleaseSRWLockShared(&live_server::effectsValueLock);
        live_server::effectsListReady.store(false, std::memory_order_release);
        EffectsStage& stage = which ? effectsAfter : effectsBefore;
        stage.effects = SplitList(list);
        stage.reload = true;
        effectsEnabled = true;
        // The line to keep in [Effects]
        Log("status stage=effects list %s = %s", which ? "AfterUpscale" : "Effects", list.c_str());
    }
    if (live_server::effectsValueReady.load(std::memory_order_acquire)) {
        AcquireSRWLockShared(&live_server::effectsValueLock);
        const std::string name = live_server::effectsValueName, value = live_server::effectsValueText;
        ReleaseSRWLockShared(&live_server::effectsValueLock);
        live_server::effectsValueReady.store(false, std::memory_order_release);
        if (value.empty()) effectsSettings.values.erase(name);
        else effectsSettings.values[name] = value;
        effectsBefore.reload = effectsAfter.reload = true;
        // The line to copy into [Effects.Values] to keep it
        Log("status stage=effects value %s = %s", name.c_str(), value.empty() ? "(default)" : value.c_str());
    }
    live_server::effectsStatus.store(unsigned(effectsBefore.host.Current()) | unsigned(effectsAfter.host.Current()) << 2 |
        unsigned((effectsBefore.host.Passes() + effectsAfter.host.Passes()) << 4), std::memory_order_relaxed);
    if (live_server::indirectRayTuneReady.exchange(false, std::memory_order_acquire)) {
        const auto& t = live_server::indirectRayTune;
        indirectRayLength = t[0];
        indirectRayThickness = t[1];
        indirectRayFeedback = t[2];
        Log("status stage=indirect-rays length=%.1f thickness=%.1f feedback=%.2f", t[0], t[1], t[2]);
    }
    toggle(live_server::screenReflectionsRequest, screenReflectionsEnabled, "screen-reflections");
    toggle(live_server::temporalNoiseRequest, temporalNoiseEnabled, "temporal-noise");
    toggle(live_server::objectMotionRequest, motion.enabled, "object-motion");
    toggle(live_server::detailRequest, detailEnabled, "detail-textures");
    toggle(live_server::bicubicRequest, bicubicEnabled, "bicubic");
    if (const int milli = live_server::specularAntialiasRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        specularAntialias = milli / 1000.0f;
        Log("status stage=specular-aa strength=%.3f", specularAntialias);
    }
    if (live_server::detailGlossReady.exchange(false, std::memory_order_acquire)) {
        const auto& g = live_server::detailGloss;
        detailSettings.glossLow = g[0];
        detailSettings.glossHigh = std::max(g[1], g[0] + 1e-4f);
        detailSettings.shineLow = g[2];
        detailSettings.shineHigh = std::max(g[3], g[2] + 1e-4f);
        Log("status stage=detail-textures gloss=%.3f-%.3f shine=%.3f-%.3f", g[0], g[1], g[2], g[3]);
    }
    if (live_server::detailTuneReady.exchange(false, std::memory_order_acquire)) {
        const auto& t = live_server::detailTune;
        detailSettings.colourLow = t[0];
        detailSettings.colourHigh = std::max(t[1], t[0] + 1e-4f);
        detailSettings.bumpsLow = t[2];
        detailSettings.bumpsHigh = std::max(t[3], t[2] + 1e-4f);
        detailSettings.detailedKeep = t[4];
        detailSettings.albedo = t[5];
        detailSettings.bumps = t[6];
        detailSettings.tiling = t[7];
        detailScores.Clear();
        detailScoresLogged = 0;
        Log("status stage=detail-textures tune colour=%.4f-%.4f bumps=%.4f-%.4f on_detailed=%.2f albedo=%.2f grain_bumps=%.2f tiling=%.1f",
            t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
    }
    if (const int milli = live_server::rtBounceStrengthRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        rtBounceStrength = milli / 1000.0f;
        Log("status stage=rt-bounce strength=%.3f", rtBounceStrength);
    }
    if (const int milli = live_server::ambientScaleRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        rtAmbientScale = milli / 1000.0f;
        Log("status stage=rt-ambient-scale scale=%.3f source=live", rtAmbientScale);
    }
    if (const int milli = live_server::bounceEmissiveRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        rtBounceEmissive = milli / 1000.0f;
        Log("status stage=rt-bounce emissive=%.2f", rtBounceEmissive);
    }
    if (const int milli = live_server::bounceOverAmbientRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        rtBounceOverAmbient = milli / 1000.0f;
        Log("status stage=rt-bounce over_ambient=%.2f", rtBounceOverAmbient);
    }
    if (const int milli = live_server::indirectStrengthRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        indirectLightStrength = milli / 1000.0f;
        Log("status stage=indirect-light strength=%.3f", indirectLightStrength);
    }
    if (const int milli = live_server::occlusionRadiusRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        occlusionRadius = std::max(milli / 1000.0f, 10.0f);
        Log("status stage=ambient-occlusion radius=%.1f", occlusionRadius);
    }
    if (const int milli = live_server::skinScatterRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        skinScatterStrength = milli / 1000.0f;
        Log("status stage=skin-scatter strength=%.2f", skinScatterStrength);
    }
    if (const int milli = live_server::skinWidthRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        skinScatterWidth = milli / 1000.0f;
        Log("status stage=skin-scatter width=%.2f", skinScatterWidth);
    }
    if (const int mask = live_server::skinMaskRequest.exchange(-1, std::memory_order_relaxed); mask >= 0) {
        skinScatterMask = mask != 0;
        Log("status stage=skin-scatter mask=%d", mask);
    }
    if (const int milli = live_server::occlusionThinRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        occlusionThin = milli / 1000.0f;
        Log("status stage=ambient-occlusion thin=%.2f", occlusionThin);
    }
    if (const int milli = live_server::occlusionStrengthRequest.exchange(-1, std::memory_order_relaxed); milli >= 0) {
        occlusionStrength = milli / 1000.0f;
        Log("status stage=ambient-occlusion strength=%.3f", occlusionStrength);
    }
    reflectionScene.NewFrame();
    detailScores.NewFrame();
    live_server::lightingStatus.store(unsigned(indirectLightEnabled) | (unsigned(reflectionFilterEnabled) << 1) |
        (unsigned(occlusionEnabled) << 2) | (unsigned(temporalNoiseEnabled) << 3) | (unsigned(motion.enabled) << 4) |
        (unsigned(detailEnabled) << 5) | (unsigned(screenReflectionsEnabled) << 6) | (unsigned(indirectRays) << 7),
        std::memory_order_relaxed);
}

void PublishCloudSettings()
{
    live_server::PublishCloudSettings({int(cloudsEnabled), int(std::lround(cloudCoverage * 1000.0f)),
        int(std::lround(cloudOpacity * 1000.0f))});
}

void EndCloudFrame(bool togglePressed)
{
    const auto settings = live_server::TakeCloudSettings();
    bool enabled = settings.enabled < 0 ? cloudsEnabled : settings.enabled != 0;
    if (togglePressed) enabled = !cloudsEnabled;
    const float coverage = settings.coverage < 0 ? cloudCoverage : settings.coverage / 1000.0f;
    const float opacity = settings.opacity < 0 ? cloudOpacity : settings.opacity / 1000.0f;
    if (enabled != cloudsEnabled || coverage != cloudCoverage || opacity != cloudOpacity) {
        cloudsEnabled = enabled;
        cloudCoverage = coverage;
        cloudOpacity = opacity;
        live.reset = true;
        PublishCloudSettings();
        Log("status stage=volumetric-clouds enabled=%d coverage=%.3f opacity=%.3f", cloudsEnabled, cloudCoverage, cloudOpacity);
    }
    cloudFrameTime = GetTickCount64();
    ++cloudFrameIndex;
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

    const bool modifiers = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    const bool keyDown = modifiers && (GetAsyncKeyState(VK_F8) & 0x8000);
    const bool replayKeyDown = modifiers && (GetAsyncKeyState(VK_F9) & 0x8000);
    const bool fsrKeyDown = modifiers && (GetAsyncKeyState(VK_F10) & 0x8000);
    const bool anisotropyKeyDown = modifiers && (GetAsyncKeyState(VK_F11) & 0x8000);
    const bool contactKeyDown = modifiers && (GetAsyncKeyState(VK_F7) & 0x8000);
    const bool cloudsKeyDown = modifiers && (GetAsyncKeyState(VK_F6) & 0x8000);
    const bool fsrKeyPressed = fsrKeyDown && !fsrKeyWasDown;
    fsrKeyWasDown = fsrKeyDown;
    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    // Before LiveEndFrame forgets the frame's camera
    RtSceneEndFrame();
    LiveEndFrame(fsrKeyPressed && foreground == GetCurrentProcessId());
    if (anisotropyKeyDown && !anisotropyKeyWasDown && foreground == GetCurrentProcessId()) {
        anisotropy = anisotropy ? 0 : anisotropyOn;
        live.reset = true;
        Log("status stage=material-anisotropy level=%lu", static_cast<unsigned long>(anisotropy));
    }
    anisotropyKeyWasDown = anisotropyKeyDown;
    EndContactShadowFrame(contactKeyDown && !contactKeyWasDown && foreground == GetCurrentProcessId());
    EndLightingFrame();
    contactKeyWasDown = contactKeyDown;
    EndCloudFrame(cloudsKeyDown && !cloudsKeyWasDown && foreground == GetCurrentProcessId());
    cloudsKeyWasDown = cloudsKeyDown;
    const bool rtViewKeyDown = modifiers && (GetAsyncKeyState(VK_F5) & 0x8000);
    if (const int skip = live_server::rtSkipRequest.exchange(-1, std::memory_order_relaxed); skip >= 0) {
        rtSkip = std::uint32_t(skip) & fsr_link::RtSkipMask;
        Log("status stage=rt-skip mask=%u source=live", rtSkip);
    }
    const int rtViewRequested = live_server::rtViewRequest.exchange(-1, std::memory_order_relaxed);
    if (rtEnabled && rtViewRequested >= 0) {
        rtView = std::uint32_t(rtViewRequested);
        Log("status stage=rt-view view=%u source=live", rtView);
    } else if (rtViewKeyDown && !rtViewKeyWasDown && foreground == GetCurrentProcessId() && rtEnabled) {
        rtView = (rtView + 1) % 6;
        Log("status stage=rt-view view=%u", rtView);
    }
    rtViewKeyWasDown = rtViewKeyDown;
    live_server::rtViewStatus.store(rtEnabled ? int(rtView) : -1, std::memory_order_relaxed);
    if (const int ao = live_server::rtAoRequest.exchange(-1, std::memory_order_relaxed); ao >= 0 && rtEnabled &&
        bool(ao) != rtAmbientOcclusion) {
        rtAmbientOcclusion = ao != 0;
        Log("status stage=rt-ao enabled=%d source=live", rtAmbientOcclusion);
    }
    live_server::rtAoStatus.store(rtEnabled ? int(rtAmbientOcclusion) : -1, std::memory_order_relaxed);
    if (const int on = live_server::rtBounceRequest.exchange(-1, std::memory_order_relaxed); on >= 0 && rtEnabled &&
        bool(on) != rtBounce) {
        rtBounce = on != 0;
        Log("status stage=rt-bounce enabled=%d source=live", rtBounce);
    }
    live_server::rtBounceStatus.store(rtEnabled ? int(rtBounce) : -1, std::memory_order_relaxed);
    const auto setRayTracing = [&](auto& request, auto& status, bool& value, const char* name) {
        if (const int on = request.exchange(-1, std::memory_order_relaxed); on >= 0 && rtEnabled && bool(on) != value) {
            value = on != 0;
            Log("status stage=%s enabled=%d source=live", name, value);
        }
        status.store(rtEnabled ? int(value) : -1, std::memory_order_relaxed);
    };
    setRayTracing(live_server::rtReflectionsRequest, live_server::rtReflectionsStatus, rtReflections, "rt-reflections");
    setRayTracing(live_server::rtLampShadowsRequest, live_server::rtLampShadowsStatus, rtLampShadows, "rt-lamp-shadows");
    setRayTracing(live_server::rtLampLightRequest, live_server::rtLampLightStatus, rtLampLight, "rt-lamp-light");
    setRayTracing(live_server::rtFastReflectionsRequest, live_server::rtFastReflectionsStatus, rtFastReflections,
        "rt-fast-reflections");
    setRayTracing(live_server::rtCharactersRequest, live_server::rtCharactersStatus, rtCharacters, "rt-characters");
    PollLightScan();
    const bool keyPressed = keyDown && !keyWasDown;
    const bool replayKeyPressed = replayKeyDown && !replayKeyWasDown;
    keyWasDown = keyDown;
    replayKeyWasDown = replayKeyDown;
    if (capturedDevice) {
        if (replayCapture.requested) {
            FinishReplayFrame(device);
            ReleaseSRWLockExclusive(&captureLock);
            return;
        }
        FinishCapture(device, capturedDevice == device ? (present ? "present" : "endscene") : "device-changed");
    }
    using live_server::CaptureState;
    auto state = live_server::captureState.load(std::memory_order_acquire);
    const bool fileRequested = PollCaptureRequest();
    if (state == CaptureState::Queued || state == CaptureState::QueuedReplay) {
        live_server::captureState.store(CaptureState::Capturing, std::memory_order_release);
        if (state == CaptureState::QueuedReplay) StartReplay(device, "live");
        else StartCapture(device, "live");
    } else if (state == CaptureState::Idle && (keyPressed || replayKeyPressed || fileRequested)) {
        DWORD foregroundProcess = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
        if (foregroundProcess == GetCurrentProcessId() &&
            live_server::captureState.compare_exchange_strong(state, CaptureState::Capturing)) {
            if (replayKeyPressed) {
                StartReplay(device, "hotkey");
            } else if (fileRequested && DeleteFileW(captureRequestPath)) {
                requestSeen = false;
                StartCapture(device, "file");
            } else if (keyPressed) {
                StartCapture(device, "hotkey");
            } else {
                live_server::captureState.store(CaptureState::Idle, std::memory_order_release);
            }
        } else if (foregroundProcess != GetCurrentProcessId() && (keyPressed || replayKeyPressed)) {
            Log("status stage=hotkey-ignored reason=game-not-foreground");
        }
    }
    ReleaseSRWLockExclusive(&captureLock);
}

void BufferCensusTick();

#include "graphics_menu.inl"

HRESULT WINAPI ObservePresent(IDirect3DDevice9* device, const RECT* source, const RECT* destination,
    HWND window, const RGNDATA* dirtyRegion)
{
    BufferCensusTick();
    UnbindMotion(device);
    LiveBeforePresent(device);
    if (scale.intermediateReady && scale.hudPhase && scale.device == device && !graphicsMenuOpen) {
        IDirect3DSurface9* back = nullptr;
        if (SUCCEEDED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) && back) {
            if (SUCCEEDED(original.StretchRect(device, back, nullptr, scale.savedFrame, nullptr, D3DTEXF_NONE)) &&
                SUCCEEDED(original.StretchRect(device, scale.generated, nullptr, back, nullptr, D3DTEXF_NONE))) {
                if (DrawHud(device, back) && SUCCEEDED(original.Present(device, source, destination, window, dirtyRegion))) {
                    IDirect3DSurface9_Release(back);
                    back = nullptr;
                    original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back);
                }
                if (back) original.StretchRect(device, scale.savedFrame, nullptr, back, nullptr, D3DTEXF_NONE);
            }
            if (back) IDirect3DSurface9_Release(back);
        }
    }
    scale.intermediateReady = false;
    ScalePresent(device);
    GraphicsMenu(device);
    FrameBoundary(device, true);
    return original.Present(device, source, destination, window, dirtyRegion);
}

// Clear writes every bound render target: the motion target must not be one of them
HRESULT WINAPI ObserveClear(IDirect3DDevice9* device, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color,
    float z, DWORD stencil)
{
    UnbindMotion(device);
    return original.Clear(device, count, rects, flags, color, z, stencil);
}

HRESULT WINAPI ObserveEndScene(IDirect3DDevice9* device)
{
    UnbindMotion(device);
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

// Buffer census: which pool and usage the game's vertex and index buffers are made with, and how often each kind is
// locked and with which flags. Answers whether level geometry can be read on the CPU (managed or system memory, or
// written once into a static default buffer that a copy at Unlock could keep) for a scene sent to a ray tracer.
// Logged every 10 s when something changed, as "status stage=buffer-census".
namespace buffer_census {

// Kind of buffer: pool (default, managed, system memory, other) x dynamic usage
constexpr unsigned Kinds = 8;
unsigned KindOf(D3DPOOL pool, DWORD usage)
{
    const unsigned poolIndex = pool == D3DPOOL_DEFAULT ? 0u : pool == D3DPOOL_MANAGED ? 1u : pool == D3DPOOL_SYSTEMMEM ? 2u : 3u;
    return poolIndex * 2 + ((usage & D3DUSAGE_DYNAMIC) ? 1u : 0u);
}
const char* KindName(unsigned kind)
{
    static const char* names[Kinds] = {"default", "default-dynamic", "managed", "managed-dynamic", "sysmem",
        "sysmem-dynamic", "other", "other-dynamic"};
    return names[kind];
}

struct Counters {
    std::atomic<unsigned> created[Kinds]{};
    std::atomic<unsigned long long> bytes[Kinds]{};
    std::atomic<unsigned> largest[Kinds]{};
    std::atomic<unsigned> writeOnly[Kinds]{};
    std::atomic<unsigned> locks[Kinds]{};
    std::atomic<unsigned> readOnlyLocks[Kinds]{};
    std::atomic<unsigned> discardLocks[Kinds]{};
    std::atomic<unsigned> noOverwriteLocks[Kinds]{};
};
Counters vertex;
Counters index;
std::atomic<unsigned> changes{0};
std::atomic<unsigned> fvfBuffers{0};
unsigned loggedChanges = 0;
ULONGLONG lastLog = 0;

IDirect3DVertexBuffer9Vtbl* vertexTable = nullptr;
IDirect3DIndexBuffer9Vtbl* indexTable = nullptr;
IDirect3DVertexBuffer9Vtbl originalVertex;
IDirect3DIndexBuffer9Vtbl originalIndex;

void Created(Counters& counters, D3DPOOL pool, DWORD usage, UINT length)
{
    const unsigned kind = KindOf(pool, usage);
    counters.created[kind].fetch_add(1, std::memory_order_relaxed);
    counters.bytes[kind].fetch_add(length, std::memory_order_relaxed);
    unsigned largest = counters.largest[kind].load(std::memory_order_relaxed);
    while (length > largest && !counters.largest[kind].compare_exchange_weak(largest, length, std::memory_order_relaxed)) {}
    if (usage & D3DUSAGE_WRITEONLY) counters.writeOnly[kind].fetch_add(1, std::memory_order_relaxed);
    changes.fetch_add(1, std::memory_order_relaxed);
}

void Locked(Counters& counters, D3DPOOL pool, DWORD usage, DWORD flags)
{
    const unsigned kind = KindOf(pool, usage);
    counters.locks[kind].fetch_add(1, std::memory_order_relaxed);
    if (flags & D3DLOCK_READONLY) counters.readOnlyLocks[kind].fetch_add(1, std::memory_order_relaxed);
    if (flags & D3DLOCK_DISCARD) counters.discardLocks[kind].fetch_add(1, std::memory_order_relaxed);
    if (flags & D3DLOCK_NOOVERWRITE) counters.noOverwriteLocks[kind].fetch_add(1, std::memory_order_relaxed);
    // Dynamic buffers are locked every frame: counting them as a change would log every 10 s forever
    if (!(usage & D3DUSAGE_DYNAMIC)) changes.fetch_add(1, std::memory_order_relaxed);
}

// The ray-traced scene's copies: a managed, static buffer's lock is remembered and what the game wrote is copied at
// Unlock (system memory, cheap to read). Each copied buffer carries a sentinel in its private data, which the runtime
// releases with the buffer, and the copy goes with it.
bool copyBuffers = false;
rt_scene::Store store;

struct PendingLock {
    void* data;
    UINT offset, size, total;
    std::uint32_t indexSize;
};
std::mutex pendingMutex;
std::unordered_map<const void*, PendingLock> pending;

struct Sentinel {
    IUnknownVtbl* lpVtbl;
    LONG references;
    const void* buffer;
};
HRESULT WINAPI SentinelQueryInterface(IUnknown*, REFIID, void** object)
{
    if (object) *object = nullptr;
    return E_NOINTERFACE;
}
ULONG WINAPI SentinelAddRef(IUnknown* self)
{
    return ULONG(InterlockedIncrement(&reinterpret_cast<Sentinel*>(self)->references));
}
std::unordered_map<const void*, std::vector<std::uint8_t>> dynamicShadows;
struct PendingDynamic {
    void* gpuPtr = nullptr;
    UINT offset = 0;
    UINT size = 0;
};
std::unordered_map<const void*, PendingDynamic> pendingDynamic;

ULONG WINAPI SentinelRelease(IUnknown* self)
{
    auto* sentinel = reinterpret_cast<Sentinel*>(self);
    const LONG references = InterlockedDecrement(&sentinel->references);
    if (!references) {
        store.Erase(sentinel->buffer);
        {
            std::lock_guard lock(pendingMutex);
            dynamicShadows.erase(sentinel->buffer);
            pendingDynamic.erase(sentinel->buffer);
        }
        delete sentinel;
    }
    return ULONG(references);
}
IUnknownVtbl sentinelTable = {SentinelQueryInterface, SentinelAddRef, SentinelRelease};
// {0E2B6F3A-5C1D-4F7E-9A48-3B7D1C9E2F61}
constexpr GUID SentinelGuid = {0x0e2b6f3a, 0x5c1d, 0x4f7e, {0x9a, 0x48, 0x3b, 0x7d, 0x1c, 0x9e, 0x2f, 0x61}};

bool Copied(D3DPOOL pool, DWORD usage, DWORD flags)
{
    return copyBuffers && pool == D3DPOOL_MANAGED && !(usage & D3DUSAGE_DYNAMIC) && !(flags & D3DLOCK_READONLY);
}

void Remember(const void* buffer, void* data, UINT offset, UINT size, UINT total, std::uint32_t indexSize)
{
    std::lock_guard lock(pendingMutex);
    pending[buffer] = {data, offset, size, total, indexSize};
}

// The game's writes into the copy; true for a buffer copied for the first time, which then needs its sentinel
bool Take(const void* buffer)
{
    PendingLock lock{};
    {
        std::lock_guard guard(pendingMutex);
        const auto found = pending.find(buffer);
        if (found == pending.end()) return false;
        lock = found->second;
        pending.erase(found);
    }
    const bool fresh = !store.With(buffer, [](const rt_scene::BufferCopy* copy) { return copy != nullptr; });
    store.Write(buffer, lock.total, lock.indexSize, lock.offset, lock.size, lock.data);
    return fresh;
}

template <typename Buffer>
void AttachSentinel(Buffer* buffer, HRESULT (WINAPI* setPrivateData)(Buffer*, REFGUID, const void*, DWORD, DWORD))
{
    auto* sentinel = new (std::nothrow) Sentinel{&sentinelTable, 1, buffer};
    if (!sentinel) return;
    IUnknown* unknown = reinterpret_cast<IUnknown*>(sentinel);
    // With D3DSPD_IUNKNOWN the data pointer is the interface itself (d3d9, DXVK and wined3d all AddRef it)
    if (FAILED(setPrivateData(buffer, SentinelGuid, unknown, sizeof(unknown), D3DSPD_IUNKNOWN))) {
        // No way to learn when it goes: drop the copy rather than keep one a later buffer at this address could match
        store.Erase(buffer);
    }
    SentinelRelease(unknown);
}

HRESULT WINAPI LockVertex(IDirect3DVertexBuffer9* buffer, UINT offset, UINT size, void** data, DWORD flags)
{
    D3DVERTEXBUFFER_DESC desc;
    const bool described = SUCCEEDED(originalVertex.GetDesc(buffer, &desc));
    if (described) Locked(vertex, desc.Pool, desc.Usage, flags);
    const HRESULT result = originalVertex.Lock(buffer, offset, size, data, flags);
    if (SUCCEEDED(result) && described && data && *data) {
        if (Copied(desc.Pool, desc.Usage, flags)) {
            Remember(buffer, *data, offset, size, desc.Size, 0);
        } else if (copyBuffers && (desc.Usage & D3DUSAGE_DYNAMIC) && !(flags & D3DLOCK_READONLY) &&
                   desc.Size > 0 && desc.Size <= 512u * 1024u && offset < desc.Size) {
            const UINT span = size ? std::min(size, desc.Size - offset) : (desc.Size - offset);
            bool fresh = false;
            {
                std::lock_guard lock(pendingMutex);
                auto& shadow = dynamicShadows[buffer];
                fresh = shadow.empty();
                if (shadow.size() != desc.Size) shadow.resize(desc.Size);
                pendingDynamic[buffer] = {*data, offset, span};
                *data = shadow.data() + offset;
            }
            if (fresh) AttachSentinel(buffer, originalVertex.SetPrivateData);
        }
    }
    return result;
}

HRESULT WINAPI UnlockVertex(IDirect3DVertexBuffer9* buffer)
{
    if (copyBuffers) {
        PendingDynamic dyn{};
        bool hadDyn = false;
        {
            std::lock_guard lock(pendingMutex);
            const auto found = pendingDynamic.find(buffer);
            if (found != pendingDynamic.end()) {
                dyn = found->second;
                pendingDynamic.erase(found);
                const auto sh = dynamicShadows.find(buffer);
                if (sh != dynamicShadows.end() && dyn.offset + dyn.size <= sh->second.size()) {
                    std::memcpy(dyn.gpuPtr, sh->second.data() + dyn.offset, dyn.size);
                }
                hadDyn = true;
            }
        }
        if (!hadDyn && Take(buffer)) AttachSentinel(buffer, originalVertex.SetPrivateData);
    }
    return originalVertex.Unlock(buffer);
}

template <typename Fn>
bool WithDynamicVertexCopy(const void* buffer, Fn&& fn)
{
    std::lock_guard lock(pendingMutex);
    const auto found = dynamicShadows.find(buffer);
    if (found == dynamicShadows.end() || found->second.empty()) return false;
    fn(found->second.data(), found->second.size());
    return true;
}

HRESULT WINAPI LockIndex(IDirect3DIndexBuffer9* buffer, UINT offset, UINT size, void** data, DWORD flags)
{
    D3DINDEXBUFFER_DESC desc;
    const bool described = SUCCEEDED(originalIndex.GetDesc(buffer, &desc));
    if (described) Locked(index, desc.Pool, desc.Usage, flags);
    const HRESULT result = originalIndex.Lock(buffer, offset, size, data, flags);
    if (SUCCEEDED(result) && described && data && *data && Copied(desc.Pool, desc.Usage, flags))
        Remember(buffer, *data, offset, size, desc.Size, desc.Format == D3DFMT_INDEX32 ? 4 : 2);
    return result;
}

HRESULT WINAPI UnlockIndex(IDirect3DIndexBuffer9* buffer)
{
    if (copyBuffers && Take(buffer)) AttachSentinel(buffer, originalIndex.SetPrivateData);
    return originalIndex.Unlock(buffer);
}

template <typename Method>
bool Patch(Method& slot, Method hook)
{
    DWORD protection;
    if (!VirtualProtect(&slot, sizeof(slot), PAGE_READWRITE, &protection)) return false;
    slot = hook;
    DWORD ignored;
    VirtualProtect(&slot, sizeof(slot), protection, &ignored);
    return true;
}

// DXVK shares one method table among all buffers of a class: hooked from the first buffer made.
// Locks before the first creation seen here are not counted.
void HookVertexTable(IDirect3DVertexBuffer9* buffer)
{
    if (vertexTable || !buffer) return;
    AcquireSRWLockExclusive(&captureLock);
    if (!vertexTable) {
        vertexTable = buffer->lpVtbl;
        originalVertex = *vertexTable;
        const bool hooked = Patch(vertexTable->Lock, LockVertex) && Patch(vertexTable->Unlock, UnlockVertex);
        Log("status stage=buffer-census-hook kind=vertex lock=%d", hooked);
    }
    ReleaseSRWLockExclusive(&captureLock);
}

void HookIndexTable(IDirect3DIndexBuffer9* buffer)
{
    if (indexTable || !buffer) return;
    AcquireSRWLockExclusive(&captureLock);
    if (!indexTable) {
        indexTable = buffer->lpVtbl;
        originalIndex = *indexTable;
        const bool hooked = Patch(indexTable->Lock, LockIndex) && Patch(indexTable->Unlock, UnlockIndex);
        Log("status stage=buffer-census-hook kind=index lock=%d", hooked);
    }
    ReleaseSRWLockExclusive(&captureLock);
}

void LogCounters(const char* name, Counters& counters)
{
    for (unsigned kind = 0; kind < Kinds; ++kind) {
        const unsigned created = counters.created[kind].load(std::memory_order_relaxed);
        const unsigned locks = counters.locks[kind].load(std::memory_order_relaxed);
        if (!created && !locks) continue;
        Log("status stage=buffer-census buffer=%s kind=%s created=%u mb=%.1f largest_kb=%u write_only=%u locks=%u "
            "read_only=%u discard=%u no_overwrite=%u",
            name, KindName(kind), created, double(counters.bytes[kind].load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
            counters.largest[kind].load(std::memory_order_relaxed) / 1024, counters.writeOnly[kind].load(std::memory_order_relaxed),
            locks, counters.readOnlyLocks[kind].load(std::memory_order_relaxed),
            counters.discardLocks[kind].load(std::memory_order_relaxed),
            counters.noOverwriteLocks[kind].load(std::memory_order_relaxed));
    }
}

} // namespace buffer_census

// The ray-traced scene's instances: Sikkmod's depth-pass draws of opaque objects into the scene's depth target
struct RtGather {
    rt_scene::Frame frame;
    rt_scene::FrameStats last;
    ULONGLONG lastLog = 0;
    unsigned frames = 0, noCamera = 0;
    unsigned noPosition = 0;     // draws whose declaration has no float3/float4 position in stream 0
    // Depth-pass draws seen since the last log line and why some were not taken
    unsigned depthDraws = 0, notTriangleList = 0, noBuffers = 0, noMatrix = 0;
    // Skeletal draws that could not be skinned, by the first reason; the first of them logged with its layout
    unsigned skinNoWeights = 0, skinNoIndices = 0, skinNoBones = 0, skinBoneCount = 0, skinConstants = 0;
    bool skinRejectLogged = false;
    // One frame every log interval: every indexed draw, to see which passes draw the level's big buffers
    struct DrawSample {
        const void* vertexBuffer;
        std::uint64_t vertexShader, pixelShader;
        std::uint32_t triangles;
        bool depthPass;
    };
    bool sampling = false, sampleNext = false;
    std::vector<DrawSample> samples;
} rtGather;

// Sikkmod's depth pass: its depth-encoding pixel shader, a known depth vertex shader, into the scene-sized depth
// target, no blending. Sets the vertex shader's metadata and depth-scale register.
bool DepthPassDraw(IDirect3DDevice9* device, const shader_bytecode::Metadata*& vertexMetadata, int& scaleRegister,
    int* depthDiffuseSlot = nullptr)
{
    IDirect3DPixelShader9* pixel = nullptr;
    if (FAILED(IDirect3DDevice9_GetPixelShader(device, &pixel)) || !pixel) return false;
    UseShaderTable(device);
    // LookupShader takes the references; the device keeps both shaders alive through the draw
    const auto& pixelMetadata = LookupShader(pixel);
    if (!pixelMetadata.depthEncodeRG || !pixelMetadata.depthEncodeBA) return false;
    if (depthDiffuseSlot) *depthDiffuseSlot = pixelMetadata.diffuseSampler;
    IDirect3DVertexShader9* vertexShader = nullptr;
    if (FAILED(IDirect3DDevice9_GetVertexShader(device, &vertexShader)) || !vertexShader) return false;
    vertexMetadata = &LookupShader(vertexShader);
    scaleRegister = object_motion::DepthScaleRegister(vertexMetadata->hash);
    if (scaleRegister < 0 || vertexMetadata->objectToClip < 0) return false;

    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return false;
    D3DSURFACE_DESC desc{};
    const HRESULT described = IDirect3DSurface9_GetDesc(target, &desc);
    IDirect3DSurface9_Release(target);
    DWORD blend = 0;
    IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend);
    return SUCCEEDED(described) && target != live.backBuffer && desc.Width == live.width && desc.Height == live.height &&
        desc.Format == D3DFMT_A8R8G8B8 && !blend;
}

void SampleDraw(IDirect3DDevice9* device, UINT count, bool depthPass)
{
    if (rtGather.samples.size() >= 65536) return;
    IDirect3DVertexBuffer9* buffer = nullptr;
    UINT offset = 0, stride = 0;
    IDirect3DDevice9_GetStreamSource(device, 0, &buffer, &offset, &stride);
    if (buffer) IDirect3DVertexBuffer9_Release(buffer);
    IDirect3DVertexShader9* vertexShader = nullptr;
    IDirect3DPixelShader9* pixelShader = nullptr;
    IDirect3DDevice9_GetVertexShader(device, &vertexShader);
    IDirect3DDevice9_GetPixelShader(device, &pixelShader);
    UseShaderTable(device);
    const std::uint64_t vertexHash = vertexShader ? LookupShader(vertexShader).hash : 0;
    const std::uint64_t pixelHash = pixelShader ? LookupShader(pixelShader).hash : 0;
    rtGather.samples.push_back({buffer, vertexHash, pixelHash, count, depthPass});
}

// The scene's way to the helper (rt_link.hpp): what it has been sent in this epoch, and the level's own geometry seen
// so far, kept while the level stays (it is placed by the identity, so a wall out of view still casts)
struct RtLink {
    HANDLE mapping = nullptr;
    std::uint8_t* view = nullptr;
    bool failed = false;
    std::uint32_t serial = 0, epoch = 1;
    std::uint64_t erasures = 0;
    std::unordered_set<std::uint64_t> sent;
    std::unordered_map<std::uint64_t, rt_scene::Instance> level;
    std::vector<std::uint8_t> geometry;
    std::vector<rt_link::InstanceRecord> instances;
    std::vector<float> positions;
    std::vector<std::uint32_t> indices;
    std::vector<float> uvs;
    // Alpha channels of the diffuse maps, read while the draw had the texture bound
    struct AlphaTexture {
        UINT width = 0, height = 0;
        D3DFORMAT format = D3DFMT_UNKNOWN;
        bool readable = false;
        rt_scene::AlphaImage image;
    };
    std::unordered_map<std::uint32_t, AlphaTexture> alphaTextures; // by RtAlphaTextureId
    std::uint32_t nextAlphaTexture = 0;
    struct ColorTexture {
        rt_link::TextureRecord record{};
        std::vector<std::uint32_t> pixels;
        bool hasColor = false;
        bool emits = false;   // some texel brighter than 24 of 255 in a channel: worth an emissive map
        bool read = false;    // its image was read; the pixels go once sent, unless it emits (CacheRtEmitters reads them)
    };
    struct Material {
        std::uint32_t diffuse = 0, emissive = 0;
        std::uint32_t ambient = 0;
        std::uint32_t specular = 0; // for the lamps' highlights at reflection hits
        bool operator==(const Material&) const = default;
    };
    struct MaterialRange {
        UINT start, triangles;
        Material material;
        std::uint32_t alphaTexture = 0, alphaRef = 0;
    };
    std::unordered_map<std::uint32_t, ColorTexture> textures;
    std::unordered_map<std::uint64_t, std::vector<MaterialRange>> materials;
    std::unordered_set<std::uint32_t> sentTextures;
    std::unordered_map<std::uint64_t, Material> boundMaterials;
    std::unordered_map<std::uint64_t, std::vector<rt_link::Emitter>> emissiveGeometry;
    std::vector<rt_link::Emitter> emitterCandidates;
    std::vector<std::uint8_t> texturePayload, materialPayload;
    std::uint32_t nextTexture = 0;
    std::size_t textureCacheBytes = 0;
    // The level's lamps: every light the game has drawn since the level came, by registry slot. A lamp drawn over
    // several frames in one place is kept for as long as the level stays, so the rays light with it out of view too;
    // one that moves (a flashlight, a swinging lamp) or was seen only briefly goes a few seconds after its last draw.
    // Whether a kept lamp is still on, the helper judges from the screen (rt_trace.hlsl LampDark).
    struct LevelLight {
        rt_link::Light light;
        std::uint32_t slot = 0;        // one up, below rt_link::LightSlots
        std::uint32_t generation = 0;
        ULONGLONG firstSeen = 0, lastSeen = 0;
        std::uint64_t lastFrame = 0;   // lightFrame of its last draw
        unsigned frames = 0;           // frames it was drawn in
        bool moving = false;
        ULONGLONG lastMoved = 0;       // when it was last followed to a new place
        bool engine = false;           // read from the engine's lamp objects, not yet drawn by the game
        std::array<float, 3> travel{};
        ULONGLONG unstableShadowUntil = 0;
        bool Kept() const { return !moving && frames >= 3 && lastSeen - firstSeen >= 125; }
    };
    std::vector<LevelLight> levelLights;
    // Rigid objects that are not the level's own (chairs, crates, props): the depth pass draws them only while they
    // are in view, so each is kept, at its last place, for as long as the level stays; one drawn again near its place
    // follows (pushed, falling); one whose place is well in view but not drawn for PropMissFrames frames is gone
    struct Prop {
        rt_scene::Instance instance;
        std::uint64_t key = 0;
        std::uint64_t lastFrame = 0;
        unsigned missed = 0;
        std::uint64_t movedFrame = 0; // the last frame it was followed to a new place
        bool nearEye = false; // drawn within 80 units of the eye (the weapon in hand): kept only while drawn
    };
    std::vector<Prop> props;
    std::uint64_t propFrame = 0;
    unsigned propsRemoved = 0, propsHidden = 0;
    // Characters since the last log line: why a skeletal instance was not sent, and how many were
    unsigned skinNoWorld = 0, skinNoBones = 0, skinExtract = 0, skinBudget = 0, skinSent = 0, skinReused = 0, skinFar = 0;
    unsigned skinNearEye = 0; // the player's own skinned pieces (arms, weapon, the body whose head holds the eye), seen by reflections only
    std::uint64_t skinPayload = 0;
    // A character piece kept by where it is: its own pose key in the helper, its last placement, whether it is at rest
    struct Body {
        std::uint64_t key = 0, dynamicKey = 0;
        rt_scene::Instance instance;
        std::uint64_t lastFrame = 0, lastPose = 0; // skin payloads it was last drawn in and its pose last sent in
        std::uint64_t lastDepthFrame = 0;          // the prop frame it was last drawn in (PropDepth's numbering)
        std::vector<float> bones;                  // its last bones, to see it at rest
        unsigned still = 0, missed = 0;
        bool posedStill = false;                   // the pose sent last was a resting one
        bool eyeAnchor = false;                    // the latest vertices reached the eye
        bool own = false;                          // this piece belongs to the player
    };
    std::vector<Body> bodies;
    std::uint64_t bodySerial = 0;
    unsigned skinKept = 0;
    struct SkinMesh {
        rt_scene::SkinnedMesh mesh;
        std::vector<std::uint64_t> idlePoseKeys;
    };
    std::unordered_map<std::uint64_t, SkinMesh> skinMeshes; // by geometry key
    std::vector<std::uint32_t> freeLightSlots;
    std::uint32_t nextLightSlot = 1, lightGeneration = 0;
    unsigned engineGeneration = 0, engineEpoch = 0;
    std::uint64_t lightFrame = 0;
    double lastEye[3]{};
    bool lastEyeKnown = false;
    unsigned lightsKept = 0, lightsSent = 0, lightsDrawnSent = 0, lightsMoved = 0;
    std::vector<rt_link::Light> lightCandidates;
    unsigned payloads = 0, epochs = 0, lastGeometries = 0, lastInstances = 0, deferred = 0, lastSkinned = 0;
    unsigned alphaSent = 0, alphaUnreadable = 0;
    std::size_t lastBytes = 0;
} rtLink;

// A diffuse map's id for its alpha image, kept in its private data: a texture released and another made at the same
// address must not inherit the first one's alpha (nor its geometry key). 0 when the tag cannot be set.
std::uint32_t RtAlphaTextureId(IDirect3DBaseTexture9* texture)
{
    static constexpr GUID Tag{0x6c0b5e21, 0x93fa, 0x4d17, {0x8e, 0x52, 0x1d, 0x7a, 0xc4, 0x0f, 0x66, 0xb3}};
    std::uint32_t id = 0;
    DWORD bytes = sizeof(id);
    if (SUCCEEDED(IDirect3DBaseTexture9_GetPrivateData(texture, Tag, &id, &bytes)) && bytes == sizeof(id) && id) return id;
    id = ++rtLink.nextAlphaTexture;
    return SUCCEEDED(IDirect3DBaseTexture9_SetPrivateData(texture, Tag, &id, sizeof(id), 0)) ? id : 0;
}

// Store the diffuse cutout while its drawing pass still has the texture bound. The ray test uses strict greater.
std::pair<std::uint32_t, std::uint32_t> ReadRtCutout(IDirect3DDevice9* device, int diffuseSlot)
{
    DWORD enabled = FALSE, function = D3DCMP_ALWAYS, reference = 0;
    if (diffuseSlot < 0 || FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHATESTENABLE, &enabled)) || !enabled ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAFUNC, &function)) ||
        (function != D3DCMP_GREATER && function != D3DCMP_GREATEREQUAL) ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHAREF, &reference))) return {};
    reference &= 0xff;
    if (function == D3DCMP_GREATEREQUAL) {
        if (!reference) return {};
        --reference;
    }
    IDirect3DBaseTexture9* texture = nullptr;
    if (FAILED(IDirect3DDevice9_GetTexture(device, DWORD(diffuseSlot), &texture)) || !texture) return {};
    std::uint32_t id = 0;
    if (IDirect3DBaseTexture9_GetType(texture) == D3DRTYPE_TEXTURE) {
        auto* map = reinterpret_cast<IDirect3DTexture9*>(texture);
        D3DSURFACE_DESC top{};
        if (SUCCEEDED(IDirect3DTexture9_GetLevelDesc(map, 0, &top))) id = RtAlphaTextureId(texture);
        if (id) {
            auto& entry = rtLink.alphaTextures[id];
            if (entry.width != top.Width || entry.height != top.Height || entry.format != top.Format) {
                entry = {};
                entry.width = top.Width;
                entry.height = top.Height;
                entry.format = top.Format;
                D3DLOCKED_RECT locked{};
                if ((top.Pool == D3DPOOL_MANAGED || top.Pool == D3DPOOL_SYSTEMMEM) && top.Width <= 4096 && top.Height <= 4096 &&
                    SUCCEEDED(IDirect3DTexture9_LockRect(map, 0, &locked, nullptr, D3DLOCK_READONLY))) {
                    entry.readable = locked.Pitch > 0 && rt_scene::ReadAlphaImage(std::uint32_t(top.Format),
                        static_cast<const std::uint8_t*>(locked.pBits), std::size_t(locked.Pitch), top.Width, top.Height, entry.image);
                    IDirect3DTexture9_UnlockRect(map, 0);
                    // Preserve thin alpha-tested solids, such as a fence's wire, when reducing the texture.
                    if (entry.readable) rt_scene::HalveAlphaByMaximum(entry.image, rt_link::MaxAlphaSide);
                }
                if (!entry.readable) ++rtLink.alphaUnreadable;
            }
            if (!entry.readable) id = 0;
        }
    }
    IDirect3DBaseTexture9_Release(texture);
    return {id, reference};
}

bool ReadRtTextureImage(IDirect3DBaseTexture9* base, D3DRESOURCETYPE type, RtLink::ColorTexture& texture)
{
    const bool cube = type == D3DRTYPE_CUBETEXTURE;
    auto* flat = reinterpret_cast<IDirect3DTexture9*>(base);
    auto* volume = reinterpret_cast<IDirect3DCubeTexture9*>(base);
    const UINT levels = IDirect3DBaseTexture9_GetLevelCount(base);
    const UINT limit = cube ? rt_link::MaxCubeSide : rt_link::MaxTextureSide;
    const auto describe = [&](UINT level, D3DSURFACE_DESC* desc) {
        return cube ? IDirect3DCubeTexture9_GetLevelDesc(volume, level, desc) : IDirect3DTexture9_GetLevelDesc(flat, level, desc);
    };
    D3DSURFACE_DESC desc{};
    UINT level = 0;
    for (; level < levels; ++level) {
        if (FAILED(describe(level, &desc))) return false;
        if ((desc.Width <= limit && desc.Height <= limit) || level + 1 == levels) break;
    }
    if (!desc.Width || !desc.Height || desc.Width > 2048 || desc.Height > 2048 ||
        (desc.Pool != D3DPOOL_MANAGED && desc.Pool != D3DPOOL_SYSTEMMEM)) return false;
    const unsigned faces = cube ? 6 : 1;
    const unsigned width = std::min(desc.Width, limit), height = std::min(desc.Height, limit);
    const std::size_t faceSize = std::size_t(width) * height;
    if (rtLink.textureCacheBytes + faceSize * faces * 4 > (64u << 20)) return false;
    texture.record.width = width;
    texture.record.height = height;
    texture.record.faces |= faces;
    texture.pixels.resize(faceSize * faces);
    const bool downsample = width != desc.Width || height != desc.Height;
    std::vector<std::uint32_t> scratch;
    if (downsample) scratch.resize(std::size_t(desc.Width) * desc.Height);
    for (unsigned face = 0; face < faces; ++face) {
        const auto side = static_cast<D3DCUBEMAP_FACES>(face);
        D3DLOCKED_RECT locked{};
        const HRESULT result = cube ? IDirect3DCubeTexture9_LockRect(volume, side, level, &locked, nullptr, D3DLOCK_READONLY) :
            IDirect3DTexture9_LockRect(flat, level, &locked, nullptr, D3DLOCK_READONLY);
        if (FAILED(result)) return false;
        auto* output = texture.pixels.data() + face * faceSize;
        const bool ok = locked.Pitch > 0 && rt_color::Decode(desc.Format, static_cast<const std::uint8_t*>(locked.pBits),
            locked.Pitch, desc.Width, desc.Height, downsample ? scratch.data() : output);
        if (cube) IDirect3DCubeTexture9_UnlockRect(volume, side, level);
        else IDirect3DTexture9_UnlockRect(flat, level);
        if (!ok) return false;
        if (downsample) {
            for (unsigned y = 0; y < height; ++y)
                for (unsigned x = 0; x < width; ++x)
                    output[y * width + x] = scratch[((2 * y + 1) * desc.Height / (2 * height)) * desc.Width +
                        (2 * x + 1) * desc.Width / (2 * width)];
        }
    }
    texture.hasColor = std::any_of(texture.pixels.begin(), texture.pixels.end(),
        [](std::uint32_t pixel) { return (pixel & 0x00ffffffu) != 0; });
    texture.emits = std::any_of(texture.pixels.begin(), texture.pixels.end(), [](std::uint32_t pixel) {
        return (pixel & 0xff) > 24 || ((pixel >> 8) & 0xff) > 24 || ((pixel >> 16) & 0xff) > 24;
    });
    rtLink.textureCacheBytes += texture.pixels.size() * sizeof(std::uint32_t);
    texture.read = true;
    return true;
}

std::uint32_t ReadRtTexture(IDirect3DDevice9* device, DWORD sampler)
{
    static constexpr GUID Tag{0x311a8cd4, 0x7d43, 0x474b, {0xa8, 0x04, 0xf1, 0xcb, 0x2d, 0x2f, 0x39, 0x43}};
    IDirect3DBaseTexture9* base = nullptr;
    if (FAILED(IDirect3DDevice9_GetTexture(device, sampler, &base)) || !base) return 0;
    const auto type = IDirect3DBaseTexture9_GetType(base);
    DWORD srgb = 0;
    IDirect3DDevice9_GetSamplerState(device, sampler, D3DSAMP_SRGBTEXTURE, &srgb);
    std::uint32_t result = 0;
    if (type == D3DRTYPE_TEXTURE || type == D3DRTYPE_CUBETEXTURE) {
        std::array<std::uint32_t, 2> tags{};
        DWORD bytes = sizeof(tags);
        if (FAILED(IDirect3DBaseTexture9_GetPrivateData(base, Tag, tags.data(), &bytes)) || bytes != sizeof(tags)) tags = {};
        auto& id = tags[srgb != 0];
        if (!id) {
            id = ++rtLink.nextTexture;
            if (FAILED(IDirect3DBaseTexture9_SetPrivateData(base, Tag, tags.data(), sizeof(tags), 0))) id = 0;
        }
        if (id) {
            auto [entry, first] = rtLink.textures.try_emplace(id);
            auto& texture = entry->second;
            if (first) {
                texture.record.id = id;
                texture.record.faces = srgb ? rt_link::TextureSrgb : 0;
                if (!ReadRtTextureImage(base, type, texture)) texture = {};
            }
            if (texture.read) result = id;
        }
    }
    IDirect3DBaseTexture9_Release(base);
    return result;
}

bool QueueRtTexture(std::uint32_t id)
{
    if (rtLink.sentTextures.contains(id)) return true;
    const auto found = rtLink.textures.find(id);
    if (found == rtLink.textures.end() || !found->second.read || found->second.pixels.empty()) return false;
    auto& texture = found->second;
    const auto bytes = texture.pixels.size() * sizeof(std::uint32_t);
    const auto start = rtLink.texturePayload.size();
    if (start + sizeof(texture.record) + bytes > rt_link::TextureBytes) return false;
    rtLink.texturePayload.resize(start + sizeof(texture.record) + bytes);
    auto* output = rtLink.texturePayload.data() + start;
    std::memcpy(output, &texture.record, sizeof(texture.record));
    std::memcpy(output + sizeof(texture.record), texture.pixels.data(), bytes);
    rtLink.sentTextures.insert(id);
    // The helper keeps it for the epoch: up to 512 a side the copies would crowd the game's 32-bit address space
    if (!texture.emits) {
        rtLink.textureCacheBytes -= bytes;
        std::vector<std::uint32_t>().swap(texture.pixels);
    }
    return true;
}

float EmitterArea(const rt_link::Emitter& emitter)
{
    const auto& u = emitter.edgeU;
    const auto& v = emitter.edgeV;
    return 0.5f * std::hypot(u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]);
}

void CacheRtEmitters(const rt_scene::Instance& instance, std::uint64_t key, const rt_scene::Store& store, std::uint32_t emissive)
{
    rtLink.emissiveGeometry.erase(key);
    const auto texture = rtLink.textures.find(emissive);
    if (texture == rtLink.textures.end() || !texture->second.hasColor || texture->second.pixels.empty() ||
        (texture->second.record.faces & ~rt_link::TextureSrgb) != 1 ||
        !rt_scene::Extract(store, instance, rtLink.positions, rtLink.indices)) return;
    const auto& image = texture->second;
    const auto peak = [&](float u, float v) {
        if (!std::isfinite(u) || !std::isfinite(v)) return 0.0f;
        const auto x = std::min(unsigned((u - std::floor(u)) * image.record.width), image.record.width - 1);
        const auto y = std::min(unsigned((v - std::floor(v)) * image.record.height), image.record.height - 1);
        const auto rgb = image.pixels[std::size_t(y) * image.record.width + x];
        const float level = float(std::max({rgb & 255u, (rgb >> 8) & 255u, (rgb >> 16) & 255u})) / 255.0f;
        return image.record.faces & rt_link::TextureSrgb ? level * level : level;
    };
    std::vector<rt_link::Emitter> triangles;
    for (std::uint32_t i = 0; i < instance.triangleCount; ++i) {
        const float* uv = rtLink.uvs.data() + std::size_t(i) * 6;
        if (!std::all_of(uv, uv + 6, [](float value) { return std::isfinite(value); })) continue;
        const float intensity = (peak(uv[0], uv[1]) + peak(uv[2], uv[3]) + peak(uv[4], uv[5]) +
            peak((uv[0] + uv[2] + uv[4]) / 3, (uv[1] + uv[3] + uv[5]) / 3)) * 0.25f;
        const auto* indices = rtLink.indices.data() + std::size_t(i) * 3;
        const auto* a = rtLink.positions.data() + std::size_t(indices[0]) * 3;
        const auto* b = rtLink.positions.data() + std::size_t(indices[1]) * 3;
        const auto* c = rtLink.positions.data() + std::size_t(indices[2]) * 3;
        rt_link::Emitter triangle{};
        triangle.primitive = i;
        triangle.power = std::max(intensity, 0.005f);
        for (unsigned j = 0; j < 3; ++j) {
            triangle.origin[j] = a[j];
            triangle.edgeU[j] = b[j] - a[j];
            triangle.edgeV[j] = c[j] - a[j];
        }
        if (const float area = EmitterArea(triangle); std::isfinite(area) && area > 0) triangles.push_back(triangle);
    }
    // Keep some of each emitting mesh's area in the dispatch budget. Unlisted triangles still use hemisphere rays.
    const auto kept = std::min<std::size_t>(triangles.size(), 8);
    std::partial_sort(triangles.begin(), triangles.begin() + kept, triangles.end(), [](const auto& a, const auto& b) {
        return EmitterArea(a) * a.power > EmitterArea(b) * b.power;
    });
    if (kept) rtLink.emissiveGeometry.try_emplace(key, triangles.begin(), triangles.begin() + kept);
}

const RtLink::MaterialRange* RtMaterialFor(const rt_scene::Instance& instance)
{
    const auto group = rtLink.materials.find(rt_scene::MaterialRangeKey(instance));
    if (group == rtLink.materials.end()) return nullptr;
    const auto end = std::uint64_t(instance.startIndex) + 3ull * instance.triangleCount;
    const RtLink::MaterialRange* match = nullptr;
    UINT span = 0;
    for (const auto& range : group->second) {
        if (range.start > instance.startIndex || std::uint64_t(range.start) + 3ull * range.triangles < end) continue;
        if (!span || range.triangles < span) {
            match = &range;
            span = range.triangles;
        } else if (range.triangles == span && match && (match->material != range.material ||
            match->alphaTexture != range.alphaTexture || match->alphaRef != range.alphaRef)) {
            match = nullptr;
        }
    }
    return match;
}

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

HANDLE RtSceneMapping()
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

    // First the lamps in the very place they were (two bulbs close together keep their own entries), then those a
    // little further on from a lamp drawn within the last few frames (one moving: a swinging lamp at 17 fps goes
    // further than 32 units a frame, and the entry it left became a kept lamp frozen at that phase), then new ones
    const auto sameKind = [](const rt_link::Light& a, const rt_link::Light& b) {
        return a.type == b.type && std::abs(a.inverseRadius - b.inverseRadius) <= b.inverseRadius * 0.01f;
    };
    std::vector<std::ptrdiff_t> matched(rtFrameLights.size(), -1);
    for (std::size_t i = 0; i < rtFrameLights.size(); ++i) {
        const auto& light = rtFrameLights[i];
        const std::array position{light.position[0], light.position[1], light.position[2]};
        for (std::size_t j = 0; j < registry.size(); ++j) {
            if (registry[j].lastFrame == frame || registry[j].light.type != light.type ||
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
            if (entry.lastFrame == frame || entry.lastFrame + 3 < frame || entry.light.type != light.type) continue;
            float distance = 0;
            for (unsigned axis = 0; axis < 3; ++axis) {
                const float offset = entry.light.position[axis] - light.position[axis];
                distance += offset * offset;
            }
            if (!sameKind(entry.light, light) && distance > 1.0f) continue;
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
void PropDepthStep(IDirect3DDevice9* device)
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
void RtWritePayload()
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

IDirect3DTexture9* RtOcclusionForFrame(IDirect3DDevice9* device)
{
    return RtCopyForFrame(rtOcclusion, device, rtAmbientOcclusion && rtView != 3, (live.width + 1) / 2, (live.height + 1) / 2);
}

IDirect3DTexture9* RtBounceForFrame(IDirect3DDevice9* device)
{
    return RtCopyForFrame(rtBounceCopy, device, rtBounce && rtView != 3, (live.width + 1) / 2, (live.height + 1) / 2);
}

IDirect3DTexture9* RtReflectionForFrame(IDirect3DDevice9* device)
{
    // At the render size: the helper traces the reflections there (rt_server.hpp Trace)
    return RtCopyForFrame(rtReflectionCopy, device, rtReflections && rtView != 3 && gbufferTargets.specularWritten,
        live.width, live.height);
}

IDirect3DTexture9* RtShadowsForFrame(IDirect3DDevice9* device)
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
            if (materialShader->specularSampler >= 0) material.specular = ReadRtTexture(device, materialShader->specularSampler);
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

HRESULT WINAPI ObserveCreateVertexBuffer(IDirect3DDevice9* device, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool,
    IDirect3DVertexBuffer9** buffer, HANDLE* shared)
{
    const HRESULT result = original.CreateVertexBuffer(device, length, usage, fvf, pool, buffer, shared);
    if (SUCCEEDED(result) && buffer && *buffer) {
        buffer_census::Created(buffer_census::vertex, pool, usage, length);
        if (fvf) buffer_census::fvfBuffers.fetch_add(1, std::memory_order_relaxed);
        buffer_census::HookVertexTable(*buffer);
    }
    return result;
}

HRESULT WINAPI ObserveCreateIndexBuffer(IDirect3DDevice9* device, UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool,
    IDirect3DIndexBuffer9** buffer, HANDLE* shared)
{
    const HRESULT result = original.CreateIndexBuffer(device, length, usage, format, pool, buffer, shared);
    if (SUCCEEDED(result) && buffer && *buffer) {
        buffer_census::Created(buffer_census::index, pool, usage, length);
        buffer_census::HookIndexTable(*buffer);
    }
    return result;
}

void BufferCensusTick()
{
    using namespace buffer_census;
    const ULONGLONG now = GetTickCount64();
    if (now - lastLog < 10000) return;
    lastLog = now;
    const unsigned current = changes.load(std::memory_order_relaxed);
    if (current == loggedChanges) return;
    loggedChanges = current;
    LogCounters("vertex", vertex);
    LogCounters("index", index);
    Log("status stage=buffer-census fvf_vertex_buffers=%u", fvfBuffers.load(std::memory_order_relaxed));
}

IDirect3DDevice9Vtbl* GetDeviceTable(HMODULE d3d9, IDirect3D9Vtbl*& d3dTable)
{
    auto createD3d = reinterpret_cast<IDirect3D9* (WINAPI*)(UINT)>(GetProcAddress(d3d9, "Direct3DCreate9"));
    if (!createD3d) return nullptr;
    IDirect3D9* d3d = createD3d(D3D_SDK_VERSION);
    if (!d3d) return nullptr;
    d3dTable = d3d->lpVtbl;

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
    Log("status stage=loaded schema=2 hotkey=Ctrl+Shift+F8 fsr_hotkey=Ctrl+Shift+F9 fsr_toggle=Ctrl+Shift+F10 request_file=FEAR.RenderDiagnostics.request");

    if (!SiblingPath(nullptr, L"d3d9.dll", path)) return 0;
    HMODULE d3d9 = nullptr;
    for (unsigned retry = 0; retry < 200 && !d3d9; ++retry) {
        if (!GetModuleHandleExW(0, path, &d3d9)) Sleep(50);
    }
    if (!d3d9) {
        Log("error stage=find-d3d9 expected=game-local-d3d9.dll");
        return 0;
    }

    IDirect3D9Vtbl* d3dTable = nullptr;
    IDirect3DDevice9Vtbl* table = GetDeviceTable(d3d9, d3dTable);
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

    if (SiblingPath(pluginModule, L"FEAR.RenderDiagnostics.ini", path)) {
        QueryPerformanceFrequency(&live.frequency);
        wchar_t sharpness[32]{};
        GetPrivateProfileStringW(L"FSR", L"Sharpness", L"0", sharpness, 32, path);
        const float value = std::wcstof(sharpness, nullptr);
        live.sharpness = std::isfinite(value) ? std::fmin(std::fmax(value, 0.0f), 1.0f) : 0.0f;
        live.enabled = GetPrivateProfileIntW(L"FSR", L"Enabled", 1, path) != 0;
        scale.wanted = GetPrivateProfileIntW(L"FSR", L"Upscale", 0, path) != 0;
        scale.requestedWidth = GetPrivateProfileIntW(L"FSR", L"OutputWidth", 0, path);
        scale.requestedHeight = GetPrivateProfileIntW(L"FSR", L"OutputHeight", 0, path);
        Log("status stage=fsr-settings enabled=%d sharpness=%.2f upscale=%d output=%ux%u", live.enabled, live.sharpness,
            scale.wanted, scale.requestedWidth, scale.requestedHeight);
        const auto level = static_cast<int>(GetPrivateProfileIntW(L"TextureQuality", L"Anisotropy", 8, path));
        if (level >= 2) anisotropy = anisotropyOn = static_cast<DWORD>(std::min(level, 16));
        Log("status stage=material-anisotropy level=%lu toggle=Ctrl+Shift+F11", static_cast<unsigned long>(anisotropy));
        wchar_t bias[32]{};
        GetPrivateProfileStringW(L"TextureQuality", L"LodBias", L"0", bias, 32, path);
        const float lod = std::wcstof(bias, nullptr);
        textureLodBias = std::isfinite(lod) ? std::clamp(lod, -2.0f, 0.0f) : 0.0f;
        GetPrivateProfileStringW(L"TextureQuality", L"UpscalerLodBias", L"-1", bias, 32, path);
        const float upscaler = std::wcstof(bias, nullptr);
        upscalerLodBias = std::isfinite(upscaler) ? std::clamp(upscaler, -2.0f, 0.0f) : -1.0f;
        Log("status stage=texture-lod-bias base=%.2f upscaler=%.2f", textureLodBias, upscalerLodBias);
        GetPrivateProfileStringW(L"TextureQuality", L"CAS", L"0.75", sharpness, 32, path);
        const float casValue = std::wcstof(sharpness, nullptr);
        casStrength = std::isfinite(casValue) ? std::clamp(casValue, 0.0f, 1.0f) : 0.0f;
        Log("status stage=cas-settings strength=%.3f", casStrength);
        contactEnabled = GetPrivateProfileIntW(L"ContactShadows", L"Enabled", 1, path) != 0;
        GetPrivateProfileStringW(L"ContactShadows", L"Strength", L"0.9", sharpness, 32, path);
        const float contact = std::wcstof(sharpness, nullptr);
        if (std::isfinite(contact)) contactStrength = std::clamp(contact, 0.0f, 1.0f);
        GetPrivateProfileStringW(L"ContactShadows", L"Length", L"32", sharpness, 32, path);
        const float length = std::wcstof(sharpness, nullptr);
        if (std::isfinite(length)) contactLength = std::clamp(length, 8.0f, 96.0f);
        flashlightShadows = GetPrivateProfileIntW(L"ContactShadows", L"Flashlight", 1, path) != 0;
        Log("status stage=flashlight-shadows enabled=%d", flashlightShadows);
        Log("status stage=contact-shadow-settings strength=%.2f length=%.1f", contactStrength, contactLength);
        live_server::contactShadowStatus.store(unsigned(contactEnabled), std::memory_order_relaxed);
        Log("status stage=contact-shadows enabled=%d toggle=Ctrl+Shift+F7", contactEnabled);
        cloudsEnabled = GetPrivateProfileIntW(L"VolumetricClouds", L"Enabled", 1, path) != 0;
        GetPrivateProfileStringW(L"VolumetricClouds", L"Coverage", L"0.4", sharpness, 32, path);
        const float coverage = std::wcstof(sharpness, nullptr);
        if (std::isfinite(coverage)) cloudCoverage = std::clamp(coverage, 0.0f, 1.0f);
        GetPrivateProfileStringW(L"VolumetricClouds", L"Opacity", L"1", sharpness, 32, path);
        const float opacity = std::wcstof(sharpness, nullptr);
        if (std::isfinite(opacity)) cloudOpacity = std::clamp(opacity, 0.0f, 1.0f);
        PublishCloudSettings();
        Log("status stage=volumetric-clouds-settings enabled=%d coverage=%.2f opacity=%.2f toggle=Ctrl+Shift+F6",
            cloudsEnabled, cloudCoverage, cloudOpacity);
        ReadEffectsSettings(path);
        buffer_census::copyBuffers = GetPrivateProfileIntW(L"RayTracing", L"Enabled", 0, path) != 0;
        rtEnabled = buffer_census::copyBuffers;
        rtAmbientOcclusion = rtEnabled && GetPrivateProfileIntW(L"RayTracing", L"AmbientOcclusion", 0, path) != 0;
        rtView = std::min<UINT>(GetPrivateProfileIntW(L"RayTracing", L"DebugView", 0, path), 5);
        rtBounce = rtEnabled && GetPrivateProfileIntW(L"RayTracing", L"Bounce", 0, path) != 0;
        rtReflections = rtEnabled && GetPrivateProfileIntW(L"RayTracing", L"Reflections", 0, path) != 0;
        rtLampShadows = rtEnabled && GetPrivateProfileIntW(L"RayTracing", L"LampShadows", 0, path) != 0;
        rtLampLight = rtEnabled && GetPrivateProfileIntW(L"RayTracing", L"LampLight", 0, path) != 0;
        rtCharacters = rtEnabled && GetPrivateProfileIntW(L"RayTracing", L"Characters", 1, path) != 0;
        lstrcpynW(rtSettingsPath, path, MAX_PATH);
        rtQuality = std::min(3u, unsigned(GetPrivateProfileIntW(L"RayTracing", L"Quality", 2, path)));
        rtEffects = GetPrivateProfileIntW(L"RayTracing", L"Effects", 3, path);
        rtBudget = std::clamp(unsigned(GetPrivateProfileIntW(L"RayTracing", L"BudgetMs", 10, path)), 2u, 40u);
        rtFastReflections = GetPrivateProfileIntW(L"RayTracing", L"FastReflections", 1, path) != 0;
        {
            wchar_t radius[32]{};
            GetPrivateProfileStringW(L"RayTracing", L"LightRadius", L"3000", radius, 32, path);
            const float value = std::wcstof(radius, nullptr);
            if (std::isfinite(value)) rtLightRadius = std::clamp(value, 0.0f, 100000.0f);
            light_scan::autoScan = rtEnabled && GetPrivateProfileIntW(L"RayTracing", L"LightScan", 0, path) != 0;
            GetPrivateProfileStringW(L"RayTracing", L"BounceEmissive", L"6", radius, 32, path);
            if (const float boost = std::wcstof(radius, nullptr); std::isfinite(boost)) rtBounceEmissive = std::clamp(boost, 0.0f, 64.0f);
            GetPrivateProfileStringW(L"RayTracing", L"AmbientScale", L"1", radius, 32, path);
            if (const float scale = std::wcstof(radius, nullptr); std::isfinite(scale)) rtAmbientScale = std::clamp(scale, 0.0f, 64.0f);
            GetPrivateProfileStringW(L"RayTracing", L"BounceOverAmbient", L"0.25", radius, 32, path);
            if (const float share = std::wcstof(radius, nullptr); std::isfinite(share)) rtBounceOverAmbient = std::clamp(share, 0.0f, 1.0f);
            GetPrivateProfileStringW(L"RayTracing", L"BounceStrength", rtBounceOverAmbient > 0 ? L"1" : L"0.5", radius, 32, path);
            const float strength = std::wcstof(radius, nullptr);
            if (std::isfinite(strength)) rtBounceStrength = std::clamp(strength, 0.0f, 16.0f);
            Log("status stage=rt-bounce strength=%.3f over_ambient=%.2f", rtBounceStrength, rtBounceOverAmbient);
            Log("status stage=rt-light-settings radius=%.0f light_scan=%d", rtLightRadius, light_scan::autoScan ? 1 : 0);
        }
        Log("status stage=rt-settings enabled=%d ambient_occlusion=%d bounce=%d reflections=%d lamp_shadows=%d lamp_light=%d "
            "debug_view=%u toggle=Ctrl+Shift+F5",
            rtEnabled, rtAmbientOcclusion, rtBounce, rtReflections, rtLampShadows, rtLampLight, rtView);
        GetPrivateProfileStringW(L"Lighting", L"IndirectLight", L"8", sharpness, 32, path);
        const float indirect = std::wcstof(sharpness, nullptr);
        indirectLightEnabled = std::isfinite(indirect) && indirect > 0.0f;
        if (indirectLightEnabled) indirectLightStrength = std::min(indirect, 16.0f);
        GetPrivateProfileStringW(L"Lighting", L"AmbientOcclusion", L"1", sharpness, 32, path);
        const float occlusion = std::wcstof(sharpness, nullptr);
        occlusionEnabled = std::isfinite(occlusion) && occlusion > 0.0f;
        if (occlusionEnabled) occlusionStrength = std::min(occlusion, 1.0f);
        GetPrivateProfileStringW(L"Lighting", L"AmbientOcclusionRadius", L"200", sharpness, 32, path);
        const float radius = std::wcstof(sharpness, nullptr);
        if (std::isfinite(radius)) occlusionRadius = std::clamp(radius, 10.0f, 400.0f);
        GetPrivateProfileStringW(L"Lighting", L"AmbientOcclusionThin", L"0.5", sharpness, 32, path);
        const float thin = std::wcstof(sharpness, nullptr);
        if (std::isfinite(thin)) occlusionThin = std::clamp(thin, 0.0f, 4.0f);
        Log("status stage=ambient-occlusion enabled=%d strength=%.3f radius=%.1f", occlusionEnabled, occlusionStrength,
            occlusionRadius);
        const auto readLighting = [&](const wchar_t* key, const wchar_t* fallback, float low, float high, float& value) {
            GetPrivateProfileStringW(L"Lighting", key, fallback, sharpness, 32, path);
            const float read = std::wcstof(sharpness, nullptr);
            if (std::isfinite(read)) value = std::clamp(read, low, high);
        };
        float rays = 1.0f;
        readLighting(L"IndirectRays", L"1", 0.0f, 1.0f, rays);
        indirectRays = rays > 0.0f;
        readLighting(L"IndirectRayLength", L"300", 20.0f, 1000.0f, indirectRayLength);
        readLighting(L"IndirectRayThickness", L"20", 1.0f, 100.0f, indirectRayThickness);
        readLighting(L"IndirectRayFeedback", L"1", 0.0f, 1.0f, indirectRayFeedback);
        Log("status stage=indirect-rays enabled=%d length=%.1f thickness=%.1f feedback=%.2f", indirectRays,
            indirectRayLength, indirectRayThickness, indirectRayFeedback);
        GetPrivateProfileStringW(L"Lighting", L"SkinScatter", L"1", sharpness, 32, path);
        const float skin = std::wcstof(sharpness, nullptr);
        skinScatterStrength = std::isfinite(skin) ? std::clamp(skin, 0.0f, 1.0f) : 0.0f;
        GetPrivateProfileStringW(L"Lighting", L"SkinScatterWidth", L"1.5", sharpness, 32, path);
        const float skinWidth = std::wcstof(sharpness, nullptr);
        if (std::isfinite(skinWidth)) skinScatterWidth = std::clamp(skinWidth, 0.2f, 8.0f);
        Log("status stage=skin-scatter strength=%.2f width=%.2f", skinScatterStrength, skinScatterWidth);
        reflectionFilterEnabled = GetPrivateProfileIntW(L"Lighting", L"ReflectionFilter", 1, path) != 0;
        GetPrivateProfileStringW(L"Lighting", L"ScreenReflectionsBlur", L"0", sharpness, 32, path);
        if (const float blur = std::wcstof(sharpness, nullptr); std::isfinite(blur)) screenReflectionBlur = std::clamp(blur, 0.0f, 1.0f);
        GetPrivateProfileStringW(L"Lighting", L"ScreenReflectionsFullRes", L"0.6", sharpness, 32, path);
        if (const float rough = std::wcstof(sharpness, nullptr); std::isfinite(rough)) screenReflectionFullRoughness = std::clamp(rough, 0.0f, 1.0f);
        matteSpecularPlaceholder = GetPrivateProfileIntW(L"Lighting", L"MatteSpecularPlaceholder", 1, path) != 0;
        GetPrivateProfileStringW(L"Lighting", L"ReflectionReactive", L"0.5", sharpness, 32, path);
        if (const float reactive = std::wcstof(sharpness, nullptr); std::isfinite(reactive)) reflectionReactive = std::clamp(reactive, 0.0f, 1.0f);
        GetPrivateProfileStringW(L"Lighting", L"ScreenReflections", L"0", sharpness, 32, path);
        const float reflectionStrength = std::wcstof(sharpness, nullptr);
        screenReflectionsEnabled = std::isfinite(reflectionStrength) && reflectionStrength > 0;
        if (screenReflectionsEnabled) screenReflectionStrength = std::min(reflectionStrength, 2.0f);
        Log("status stage=screen-reflections-settings enabled=%d strength=%.2f", screenReflectionsEnabled, screenReflectionStrength);
        temporalNoiseEnabled = GetPrivateProfileIntW(L"FSR", L"TemporalNoise", 1, path) != 0;
        motion.enabled = GetPrivateProfileIntW(L"FSR", L"ObjectMotion", 1, path) != 0;
        detailEnabled = GetPrivateProfileIntW(L"TextureQuality", L"DetailTextures", 1, path) != 0;
        const auto readFloat = [&](const wchar_t* key, float fallback, float low, float high) {
            wchar_t text[32]{};
            GetPrivateProfileStringW(L"TextureQuality", key, L"", text, 32, path);
            const float value = text[0] ? std::wcstof(text, nullptr) : fallback;
            return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
        };
        detailSettings.tiling = readFloat(L"DetailTiling", 8.0f, 1.0f, 64.0f);
        detailSettings.albedo = readFloat(L"DetailAlbedo", 0.3f, 0.0f, 1.0f);
        detailSettings.bumps = readFloat(L"DetailBumps", 0.75f, 0.0f, 2.0f);
        detailSettings.detailedKeep = readFloat(L"DetailOnDetailed", 0.15f, 0.0f, 1.0f);
        detailSettings.shiny = readFloat(L"DetailShiny", 0.15f, 0.0f, 1.0f);
        detailSettings.reliefMin = readFloat(L"DetailReliefMin", 0.1f, 0.0f, 1.0f);
        bicubicEnabled = GetPrivateProfileIntW(L"TextureQuality", L"Bicubic", 1, path) != 0;
        specularAntialias = readFloat(L"SpecularAntialiasing", 1.0f, 0.0f, 8.0f);
        specularAntialiasLimit = readFloat(L"SpecularAntialiasingMax", 0.3f, 0.0f, 1.0f);
        Log("status stage=material-quality bicubic=%d specular_aa=%.2f limit=%.2f", bicubicEnabled, specularAntialias,
            specularAntialiasLimit);
        Log("status stage=detail-textures enabled=%d tiling=%.1f albedo=%.2f bumps=%.2f", detailEnabled, detailSettings.tiling,
            detailSettings.albedo, detailSettings.bumps);
        Log("status stage=object-motion enabled=%d", motion.enabled);
        Log("status stage=temporal-noise enabled=%d", temporalNoiseEnabled);
        live_server::lightingStatus.store(unsigned(indirectLightEnabled) | (unsigned(reflectionFilterEnabled) << 1) |
            (unsigned(screenReflectionsEnabled) << 6) | (unsigned(indirectRays) << 7),
            std::memory_order_relaxed);
        Log("status stage=lighting-settings indirect=%d strength=%.3f reflection_filter=%d",
            indirectLightEnabled, indirectLightStrength, reflectionFilterEnabled);
    }

    AcquireSRWLockExclusive(&captureLock);
    original = *table;
    originalD3d = *d3dTable;
    const bool reset = InstallHook(table->Reset, original.Reset, ObserveReset);
    const bool backBuffer = InstallHook(table->GetBackBuffer, original.GetBackBuffer, ObserveGetBackBuffer);
    const bool getTarget = InstallHook(table->GetRenderTarget, original.GetRenderTarget, ObserveGetRenderTarget);
    const bool create = InstallHook(d3dTable->CreateDevice, originalD3d.CreateDevice, ObserveCreateDevice);
    Log("status stage=scale-hooks create_device=%d reset=%d get_back_buffer=%d get_render_target=%d", create, reset, backBuffer, getTarget);
    const bool rt = InstallHook(table->SetRenderTarget, original.SetRenderTarget, ObserveRenderTarget);
    const bool depth = InstallHook(table->SetDepthStencilSurface, original.SetDepthStencilSurface, ObserveDepthStencil);
    const bool texture = InstallHook(table->SetTexture, original.SetTexture, ObserveTexture);
    const bool copy = InstallHook(table->StretchRect, original.StretchRect, ObserveCopy);
    const bool draw = InstallHook(table->DrawPrimitive, original.DrawPrimitive, ObserveDrawPrimitive);
    const bool indexed = InstallHook(table->DrawIndexedPrimitive, original.DrawIndexedPrimitive, ObserveDrawIndexedPrimitive);
    const bool up = InstallHook(table->DrawPrimitiveUP, original.DrawPrimitiveUP, ObserveDrawPrimitiveUP);
    const bool indexedUp = InstallHook(table->DrawIndexedPrimitiveUP, original.DrawIndexedPrimitiveUP, ObserveDrawIndexedPrimitiveUP);
    const bool end = InstallHook(table->EndScene, original.EndScene, ObserveEndScene);
    const bool clear = InstallHook(table->Clear, original.Clear, ObserveClear);
    Log("status stage=clear-hook installed=%d", clear);
    const bool vertexBuffers = InstallHook(table->CreateVertexBuffer, original.CreateVertexBuffer, ObserveCreateVertexBuffer);
    const bool indexBuffers = InstallHook(table->CreateIndexBuffer, original.CreateIndexBuffer, ObserveCreateIndexBuffer);
    Log("status stage=buffer-census-hooks vertex=%d index=%d", vertexBuffers, indexBuffers);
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
