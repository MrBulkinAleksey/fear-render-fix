# F.E.A.R. Render Diagnostics

The plugin captures Direct3D 9 resources from the original Steam campaign on Windows, using EchoPatch and an app-local x86 DXVK. It observes calls and forwards their original arguments and return values. Buffer descriptions and addresses in the log can be matched within the same capture.

## Install and capture

1. Install EchoPatch and put the x86 DXVK `d3d9.dll` beside `FEAR.exe`.
2. Close F.E.A.R. and extract the release ZIP beside `FEAR.exe`. The plugin goes into `plugins/FEAR.RenderFix.asi`.
3. Start the campaign and press `Ctrl+Shift+F8` during gameplay to queue a diagnostic capture.
4. Retrieve `plugins/FEAR.RenderFix.log` and the BMP files named on the `snapshot` lines after the capture completes. A one-frame GPU readback can pause the game briefly.
5. The log starts fresh on each launch. Retain a separate copy when comparing two runs. To uninstall, remove `plugins/FEAR.RenderFix.asi` after exiting the game.

Look for `status stage=hooks`, followed by `status stage=present` or `status stage=endscene-fallback`. `status stage=capture-start` identifies the trigger, and `capture-end` indicates a completed capture. Samples of render-target textures use the level-zero surface identity so they can be compared with render-target bindings in the same capture.

- `depth` preserves the packed RGB and stencil-alpha bytes read from `sDepthMapSampler`. A shader match uses the Sikkmod v3 soft-shadow shader fingerprint or the sampler name in the shader constant table. The log records the actual sampler and any available screen resolution and near/far constants.
- `scene-copy` captures the source of the first copy between the back buffer and a surface at least as large. Compare it with `final` to determine whether HUD pixels appear in the copy.
- `final` shows the back buffer at the end of the captured frame.

Each BMP is top-down and stores unmodified BGRA bytes. Shader variants can omit depth constants. When a screen-sized draw exposes both named vertex transforms, the log includes the raw `mObjectToClip` and `mObjectToWorld` registers from that draw. The log records failed readbacks with their HRESULT and includes a `depth-sample match=none` record when no qualifying shader runs.

## Graphics menu and experimental rendering

Install the plugin and FSR helper from the same package. Press **Ctrl+Shift+F4** in the game. Use Up and Down to select a row, Left and Right to adjust it, and Esc to close. Changes are saved under `[RayTracing]` in the plugin INI, except `[Helper] FrameGeneration`. The menu does not pause gameplay.

Quality starts at zero host pressure. Balanced and Performance set minimum pressure to 0.32 and 0.65 respectively. Ultra also disables the fast checkerboard request. Adaptive quality can reduce sampling and filtering as the combined DXR passes exceed `BudgetMs` (10 by default). This target excludes rasterization, FSR, presentation and CPU time. The helper logs the filtered pass times and current load. Use `BudgetMs = 0` for feedback from rendered frame intervals and retired DXR measurements at `TargetFPS` (30–240, default 60). Keep the adaptive quality bit enabled for feedback.

`GpuSkinning = 1` sends bind geometry and quantized influences once per resident character mesh, then updates changed bone palettes. Unsupported weights fall back to CPU poses. Set it to 0 to compare the CPU path. On Linux, run `DXC=/path/to/dxc tests/test_gpu_skin.sh` with C++20 and Vulkan development files to check two poses on each compute device.

`EnhancedInputs = 1` supplies reactivity in HDR alpha. `MotionRepair = 1` enables short-range image matching on marked skinned surfaces with missing motion. For a diagnostic view, disable frame generation, run FSR or DLSS and set `DX12_HELPER_MOTION_DEBUG=1` before launch. The [helper guide](https://github.com/MrBulkinAleksey/dx12-render-helper/blob/89da235/README.md) explains the colours and the log comparison tool.

**Volumetric smoke** has its own `[RayTracing] VolumetricSmoke` switch, enabled by default with ray tracing and the live FSR pipeline. The game still animates its particles. For expanding streams of steam or smoke, each draw contributes its particles to a 32³ density and lighting grid. A ray through the grid integrates up to 32 samples before reaching the scene surface. Additional samples towards the dominant lamp and overhead estimate self-shadowing. Each stream has its own grid, so separate streams do not cast shadows on each other.

Other matching smoke and dust draws retain the four-sample pass per puff. Mixed or unsupported batches, additive sparks and flashes keep the game's draw. DXR reflections use up to 64 merged particles with the same drift. In render captures, `stage=smoke-plume volume=1` identifies the grid pass and `volume=0` identifies individual puffs.

To compare in place, toggle the last row in **Ctrl+Shift+F4** or send `rt-smoke off` and `rt-smoke on` over the live connection. The menu saves the setting. The live command only changes the current session. In `live_status`, `rt_smoke_particles` counts replaced particles in the last frame. A count of zero means the primary image used the original effects.

`Effects` is the sum of the enabled values. The default is 11. Use 15 to include probes and 31 to include probes and lamp scattering. The other options are experimental and can be switched independently.

| Value | Option | Scope |
| ---: | --- | --- |
| 1 | Light grid | Spatial lamp lists near the camera, with a full search outside the grid |
| 2 | Adaptive quality | GPU timing feedback for AO, bounce, reflections and filtering |
| 4 | Probe lighting | Uses three moving grids with directional samples and depth moments. Set AdaptiveGI to 0 for one grid and fixed GI sampling |
| 8 | ReSTIR DI | Reuses extra lamps in nearby cells from the previous frame. The two strongest candidates retain their own shadow rays |
| 16 | Volumetric light | Quarter-size scattering for local lights, including projected spots. Requires DXR reflections or lamp shadows |
| 32 | Reflected lamps | Small analytic cores at light positions, clipped by scene geometry |
| 64 | Reflected clouds | Approximate clouds on upward ray misses when the sky pass ran. Uses its coverage, wind and opacity with simpler noise |
| 128 | Dynamic FSR scene | Experimental. With Upscale enabled and a larger output, switches scene targets between full and 87.5% per axis based on GPU timestamps and DXR time. Keeps HUD and output size. Check the log for dynamic-scene. Without a larger output and with DXR off, only the packed FSR input shrinks (fsr-active). Both paths need GPU timestamps |
| 512 | Layered alpha | Up to three accepted alpha-masked surfaces per reflection ray. Glass absent from the traced scene keeps the original game path |

Frame generation uses `[Helper] FrameGeneration` with a supported backend. The plugin presents the intermediate image before the real frame and draws the current HUD on both. It skips the extra present on history resets, while the panel is open or when generation fails. This path uses the game's Present calls without a separate pacing thread. Compare frame intervals as well as FPS.

For visual comparisons, hold the camera still in a lamp-lit corridor, turn past a reflective floor, then walk between rooms. Look for changes in lamp brightness, old silhouettes and light bleeding through walls. Check a level transition and a resolution change with the same options. Motion correction follows skinned instance translation, so individual limbs can still leave trails.

## Build and package

The **Build Windows package** GitHub Actions workflow runs `sh build.sh` on branch pushes, pull requests and manual runs. The Windows SDK runner compiles the DX9 lighting composite with fxc and passes its bytecode to the ASI build. For a cross-build, set `FEAR_INDIRECT_PSO` to that compiled `IndirectLight` ps_3_0 binary, or supply `fxc` on PATH. Download the `FEAR.RenderFix` artifact and extract the enclosed `FEAR.RenderFix.zip`.

## MCP tools

Use `uv` as the executable and `run /absolute/path/to/fear-render-fix/mcp_server.py` as its arguments in a stdio MCP client. The server reads `log/FEAR.RenderDiagnostics.log` in the checkout by default. To use another copy, append `--log` and the absolute path. A server running on the Windows machine can point directly to the game's log.

- `capture_summary` reports startup status, capture IDs, buffer types, the depth match and any snapshots.
- `capture_events` returns frame events in order. Use the returned `next_offset` for the next page.

### Live game connection

The package enables a TCP listener on `127.0.0.1:5052` inside F.E.A.R. Set `[Live] Port = 0` in `plugins/FEAR.RenderDiagnostics.ini` to disable it. From the Windows machine running the game, open a reverse SSH tunnel to the machine running MCP. Substitute your SSH account and host.

```powershell
ssh -NT -o ExitOnForwardFailure=yes -R 127.0.0.1:5052:127.0.0.1:5052 alexey@YOUR_SERVER
```

The MCP server uses local port `5052` by default. Pass `--live-port` if the Linux end of the tunnel has a different port. Check `status stage=live-server` in the game log for the listener result.

- `live_status` reports the last render boundary, capture state and the loaded `FEAR.exe` base and size.
- `live_request_capture` queues a capture for the next render boundary.
- `live_request_fsr_replay` queues a two-frame FSR replay from the running game.
- `live_set_fsr` turns FSR on every frame on or off; the status's `fsr` field shows `on`, `off` or `failed`.
- `live_set_contact_shadows` enables or disables automatic contact shadows. `live_select_contact_shadow_light` takes rounded world coordinates from a `local-light` log record to isolate one light. Call it without coordinates to return to automatic mode. `live_status` reports `contact_shadow_lights` and `contact_shadow_draws` for the previous frame, and `contact_shadow_light` is `null` in automatic mode.
- `live_set_lighting_effect` controls `indirect_light`, `reflection_filter` and `screen_reflections` for comparisons.
- `live_set_effects` turns the ReShade FX effects on or off, or reloads them with the ini's current settings; `live_set_effect_value` changes one effect setting and reloads.
- `live_log` reads the render or DXVK log directly from the game.
- `live_read_memory` reads 1–256 bytes at an RVA inside the readable `FEAR.exe` image.
- `live_collect` saves the latest completed render log, BMPs and the DXVK log when available in a `live-<pid>-<capture>` folder beside the configured local log.

## FSR reference inputs

The Sikkmod v3 shadow blur shader reads packed RGB and multiplies the decoded value by `c0.x` to reconstruct clip-space Z. A confirmed shader match records this constant as `clip-depth-scale`. If a recognized depth encoder also draws, the log records its reciprocal from vertex constant `c4.x`.

Use the collected logs and snapshots to inspect the two camera poses or export reference inputs. Use consecutive gameplay frames with the same resolution for motion-vector testing.

```sh
uv run --script fsr_inputs.py current/FEAR.RenderDiagnostics.log \
    --previous previous/FEAR.RenderDiagnostics.log --output inputs.npz
```

Omit `--output` to inspect the camera even with older logs. The export includes RGB before the HUD, normalized Direct3D depth, current-to-previous camera motion in render pixels, and validity masks. Object motion, transparency, and projection jitter require additional in-game integration.

### FSR 3.1 replay on Windows

Use `--replay capture.ffsr` in place of `--output inputs.npz` to prepare an input for the 64-bit D3D12 replay. Download **FEAR.FsrReplay.zip** from GitHub Actions, extract it, and put `capture.ffsr` in the same directory. From that directory run:

```powershell
.\FEAR.FsrReplay.exe .\capture.ffsr .\upscaled.bmp
```

The replay pins an advertised FSR 3.1 provider, resets history for the first frame, accumulates the second, then saves it at the 1.5× Quality resolution. A replay uses the exact captured scene and depth, camera-only motion, zero jitter and nominal 60 FPS timing. Its purpose is to check the Direct3D 12 resource and AMD dispatch path before an in-game implementation. The DLLs and license come from the pinned AMD FSR SDK v2.4.0 release.

### Replay directly from a running game

1. Install `FEAR.RenderDiagnostics.zip` from the same workflow run. Extract `FEAR.FsrReplay.zip` to `plugins/fsr/` beside the ASI. The helper and both AMD DLLs should be together in `plugins/fsr/`.
2. Run the original campaign with DXVK and Sikkmod v3 soft shadows enabled. Use `SSAAScale = 1.0` so the depth and scene snapshots use the same size.
3. During gameplay press `Ctrl+Shift+F9` or call `live_request_fsr_replay` through MCP. The plugin copies two consecutive pre-HUD scene and packed depth snapshots into shared memory. The helper decodes depth, derives camera motion, and runs FSR in a separate process.
4. Look for `fsr-live-ready` and the `*-upscaled.bmp` snapshot in the render log. With MCP, use `live_status` and then `live_collect` to retrieve it. Error status and the helper output are recorded in the same log.

The replay reads back two gameplay frames and saves a separate BMP preview. The helper logs input preparation and D3D12 submission times, including transfers and the wait for completion.

### FSR on every frame

With `[FSR] Enabled = 1` in `FEAR.RenderDiagnostics.ini` and the helper in `plugins/fsr/`, the plugin runs FSR 3.1 on each frame. `Ctrl+Shift+F10` turns it on and off. It needs DXVK on Windows and Sikkmod's soft shadows, whose packed depth it decodes. Each frame the scene is shifted by a sub-pixel Halton(2, 3) offset (at least 16 phases, 8 per output pixel area of a render pixel): on shader draws with a perspective `mObjectToClip` (Sikkmod's depth pass included) into targets of the render size, and on perspective fixed-function draws, until the scene ends: the first HUD draw (no depth test, screen space or a parallel projection) into the back buffer after the game copies its scene, or Present. Lights, glows and reflective objects the game draws after that copy are part of FSR's input. FSR gets the same offset. Full-screen passes, shadow maps and the HUD keep their place; `fsr-unjittered` lines name the vertex shaders of scene-size draws left unshifted.

With `Upscale = 1` the swap chain gets the screen's size (or `OutputWidth` × `OutputHeight`) while the game renders at the resolution chosen in its options into a stand-in back buffer and depth buffer of that size. FSR writes the upscaled scene into the real back buffer. The HUD, drawn after the scene, goes to a transparent layer of the game's size, which is stretched over FSR's output at Present. Frames without FSR (menus, loading, FSR off) are stretched. The render log's `render-scale` lines show the sizes, or why the game's resolution was kept.

Fixed-function draws that test the scene's depth follow the jitter too, whatever their projection, so decals and blood on bodies stay on the surfaces they cover. The first one with a parallel projection logs `fsr-parallel-jitter`. Depth-free parallel passes stay in place. `fsr-unjittered` names each unshifted pair of vertex and pixel shaders once; `xyzrhw=1` marks screen-space vertices with depth testing, which a transform cannot shift. The game draws blood and other decals with its own shader model 1 and 2 vertex shaders, which name no `mObjectToClip`: when such a draw tests depth, a copy of its vertex shader adds the shift to the position output (`fsr-vertex-jitter`, or `fsr-vertex-jitter-skipped` for a shader that cannot take it).

Pixels without valid depth, such as the sky, move with the camera's rotation as points at infinity, not with zero motion.

Every capture logs `camera-candidate` lines: each distinct camera the scene's shader draws used, with its eye, near and far planes, field of view, first draw and number of draws. `probe=1` marks the camera FSR's motion vectors came from.

At the end of the scene, before the HUD, the plugin copies the scene and the packed depth into textures it shares with `FEAR.FsrReplay.exe --serve` on DXVK's own Vulkan queue. The helper decodes depth and camera motion on the GPU, runs FSR and hands the result back through a shared fence. The game copies it into the back buffer. The CPU of neither process waits for the GPU.

The render log shows `fsr-helper-ready`, `fsr-configured` and every 600 frames `fsr-stats` with the frames FSR ran on, the reasons it skipped others and the plugin's CPU time. The helper adds `[Helper]` lines with its GPU time. A failure is logged as `error stage=fsr-...`, and FSR stays off until the game restarts.

### Object motion

FSR gets the motion of moving objects, not only the camera's. Sikkmod's depth pass draws every opaque object with its own `mObjectToClip`; while FSR runs, a copy of its pixel shader also writes to a second render target how far the pixel's surface moved since the previous frame, from that object's previous `mObjectToClip` (found by the draw's vertex and index buffers, range and order). The helper uses it where it was written and the camera's motion elsewhere: sky, transparent effects, an object's first frame. Skinned characters move with their root transform; limbs animated within it get the motion of the root. `object-motion-active` names the first draw; `fsr-stats` counts `object_motion_draws` and those with a previous matrix (`object_motion_matched`). Set `[FSR] ObjectMotion = 0` for camera motion only. The plugin and `FEAR.FsrReplay.exe` must come from the same build.

### Temporal noise under FSR

Sikkmod v3 seeds its GTAO slices, SSR ray starts and soft-shadow blur with interleaved gradient noise of the pixel. It is the same every frame, so FSR keeps it as a fixed pattern. With FSR on, a copy of each of those shaders adds a per-frame golden-ratio offset to the noise (one operand of its `dp2add`, the constant in `c223`), and FSR averages the noise out over frames. `temporal-noise-active` names the first shader. Frames without FSR keep the original noise. Set `[FSR] TemporalNoise = 0` to turn it off.

### Material anisotropy

`[TextureQuality] Anisotropy = 8` enhances minification on the normal and specular samplers identified by the active pixel shader's constant table. The device's maximum caps the requested level. Set `Anisotropy = 0` to start with the game's settings. `Ctrl+Shift+F11` toggles the override for an in-game comparison, using 8x when no level is configured. This works with FSR on or off.

Regular captures include `material-sampler` records with the game's original minification filter, mip filter and anisotropy level. `local-light` records identify the main scene's point or projector shader pairs, project the lights to capture pixels, and report whether Sikkmod's shadow blur had already exposed the packed depth.

### Sharp textures

While FSR runs, the material textures (diffuse, normal, specular, detail and terrain layers, emissive and mask maps named in the pixel shader's constant table) get a negative mip bias: `log2(render width / output width)`, which gives them the mips of the output size, plus `[TextureQuality] UpscalerLodBias = -1`, the extra detail FSR resolves over its jittered frames. `[TextureQuality] LodBias` (0 to -2) is added always, with or without FSR. A bias the game set itself is kept and added to. As in FusionFix's texture LOD bias.

### G-buffer for the screen-space effects

FEAR renders forward, a pass per light, and keeps no normals or material colours anywhere. While the indirect light or the ambient occlusion is on, a copy of Sikkmod's ambient-pass shader (the one opaque pass that draws every surface once) also writes two more render targets: the world normal right after Sikkmod turns the normal map's normal into world space (its three `dp3` against the interpolated tangent frame), and the diffuse map's colour. The engine's lighting and shadows are untouched. The indirect light and the ambient occlusion take the normal from there instead of reconstructing it from depth, and the bounce reaching a surface comes back by that surface's own colour (linear: the diffuse map squared) instead of an estimate from the lit scene; the occlusion's multiple-bounce fit uses it too. Where the ambient pass did not draw (sky, effects, translucency) or a material has no normal map, they fall back to depth as before. `gbuffer-active` names the first shader.

### Detail textures

As FusionFix's detail textures: up close, the world's materials get a fine grain their diffuse and normal maps lack. Skinned models (characters, their faces, the arms and weapon in hand), whose vertex shaders carry bones, keep their textures as they are. How much grain a material takes follows its own textures, measured once each on a level of about 256 texels: the fine contrast of the diffuse map's light (each texel against its neighbours) and how far the normal map's normals lean. The grain adds the detail a material's own maps lack: the busier its diffuse map (fine contrast from 0.015 to 0.06) or the more dented its normal map (lean from 0.03 to 0.15), the less it takes, down to `DetailOnDetailed = 0.15` (picked in game: a concrete wall measures 0.14 and 0.03 and takes nearly all of it, a worn painted cabinet 1 and 1, its specular map as dim as the concrete's); the sky, and textures that cannot be read (the scope's view, which the game renders into a target), take none. Shiny materials (metal, paint, plastic: a specular map with a gloss, its mean alpha, from 0.35 to 0.65 and a visible highlight, its mean light from 0.08 to 0.2, or a bright highlight alone, mean light from 0.3 to 0.5; FEAR's concrete can carry a high gloss under a dim highlight) keep only `DetailShiny = 0.15` of the grain, and Sikkmod's glass shaders none. The grain's relief follows the same strength and fades out by the specular map's mean light from 0.12 to 0.25, since it catches highlights, never under `DetailReliefMin = 0.1`. The live bridge's `detail-tune <colour low> <colour high> <lean low> <lean high> <share on detailed maps> <albedo> <bumps> <tiling>` changes all of them in a running game, and forgets the scores so that the next 64 measured are logged again; `detail-gloss <gloss low> <gloss high> <light low> <light high>` sets the shiny thresholds, and `detail-pick` logs, for the surface at the centre of the screen, its shader, scores and the grain and relief it gets (`detail-pick`). The first 64 measurements are logged as `detail-texture-score`. The detail texture is tiled noise made at startup (height and slopes, its mips fading to flat grey, so distant surfaces stay as they were). A copy of every scene shader that reads `sDiffuseMapSampler` (and `sNormalMapSampler`) reads it at the same coordinates times `[TextureQuality] DetailTiling = 8` per 512 texels of the diffuse map (a 1024 texture repeats it twice as often, so a large or stretched texture keeps the grain finer than its own pattern), right after those maps, in every lighting pass of the material, and multiplies the colour by `1 + (height - 0.5) * 2 * DetailAlbedo` (0.3) and adds the slopes times `DetailBumps` (0.75) to the normal. Through a scope, whose narrow view magnifies distant walls as if they were close, the grain fades out between a vertical field of view of 50 and 35 degrees (the normal view is 70). `DetailTextures = 0` turns it off. `detail-textures-active` names the first shader.

### Bicubic filtering and specular anti-aliasing

Two more of FusionFix's texture options join the same material patch. Where a texel of the diffuse map covers more than a pixel, `[TextureQuality] Bicubic = 1` reads it with a Catmull-Rom filter in five bilinear taps, so close-up walls keep their shapes instead of soft squares; it fades in from three quarters of a texel per pixel. `SpecularAntialiasing = 1` lowers the gloss in the specular map's alpha where the normal map turns within a pixel (at most `SpecularAntialiasingMax = 0.3` of it), so highlights on fine relief stop sparkling. Both cover the world only, like the grain. Heavy ambient shaders with no room for the bicubic filter's temporaries keep the grain without it. The live bridge takes `bicubic on|off` and `specular-aa <0-8>`.

### Contrast Adaptive Sharpening

`[TextureQuality] CAS = 0.75` sets the strength of FusionFix's FidelityFX CAS pass on gameplay frames where FSR does not produce output. The pass runs before the HUD. Set `CAS = 0` to disable it or `CAS = 1` for full strength. With FSR active, `[FSR] Sharpness` controls FSR's RCAS instead.

### Local contact shadows

Supported opaque local lights in the original campaign use contact shadows automatically with Sikkmod v3 soft shadows enabled. Each light traces twelve samples through the current packed depth and applies visibility to its own RGB contribution; `[ContactShadows] Strength = 0.9` sets how dark a full contact shadow is and `Length = 32` how far towards the light it looks, in game units. The shadow fades in 44–56 game units from the light to keep its housing clear. `Ctrl+Shift+F7` toggles it. Set `[ContactShadows] Enabled = 0` to start with it off. It works with or without FSR. The first affected draw logs `contact-shadow-active`.

### Indirect light and reflections

`[Lighting] IndirectLight = 8` (0-16) adds a screen-space diffuse bounce from the lit LDR scene. It runs before FSR and the HUD and needs Sikkmod's packed depth. Sixteen taps per pixel are traced at half resolution with a depth test along their path, in a pattern that turns every frame; the result is blended into a history reprojected with the camera, or with a moving object's own motion where the depth pass wrote it, and rejected where the depth does not match. The history is upsampled with depth weights and added to the scene. `0` starts with it off.

With `IndirectRays = 1` (the default) the trace is rays instead of taps, after FusionFix's SSGI: four rays per half-resolution pixel, cosine weighted around the G-buffer normal, marched in 12 steps that grow along the ray up to `IndirectRayLength = 300` game units. A ray stops at the first surface it passes behind by less than `IndirectRayThickness = 20` (plus the step and 1% of the depth) and that faces it (its G-buffer normal, or one from the depth where the ambient pass did not draw); surfaces facing away are passed through, so a floor seen at a grazing angle does not light itself. The hit brings back the lit scene there and, from the history reprojected to the hit, the bounce that surface received last frame times its G-buffer albedo times `IndirectRayFeedback = 1`, so light bounces on over frames. Rays leaving the screen or reaching nothing bring nothing; the temporal pass and the upsampling are shared with the taps. Live: `indirect-rays on|off`, `indirect-ray <length> <thickness> <feedback>` (MCP `live_set_indirect_rays`); `live_status` reports `indirect_rays`.

`[Lighting] SkinScatter = 1` scatters light under skin (separable screen-space subsurface scattering after Jimenez et al. 2015). The G-buffer marks the albedo of skinned models' ambient draws; where that albedo is flesh-toned, each channel of the lit scene is blurred along X and then Y with its own Gaussian, red the widest, over `SkinScatterWidth = 1.5` game units at the pixel's depth, following the surface (taps off the skin or across a depth step count as the centre's own light). It runs after the indirect light and AO composite, before FSR and the HUD, and only in frames with skinned models in the G-buffer. Live: `skin-scatter <strength 0-1> <width 0.2-8>`, `skin-mask on|off` shows the mask in red.

`[Lighting] AmbientOcclusion = 1` darkens corners and the seams where surfaces meet, as FusionFix's GTAO does: three slices of four steps per pixel at half resolution, accumulated over frames with the bounce's reprojection, upsampled with depth weights and applied to the whole scene with Jimenez's multiple-bounce fit (the scene's luminance standing in for the albedo). `AmbientOcclusionRadius = 200` is in game units (FusionFix uses 1.125 m) and `AmbientOcclusionThin = 0.5` its thin occluder compensation. `0` turns it off. Sikkmod's own GTAO only reaches the ambient and fill light; this one also covers the direct light, where the seams show.

The live bridge takes `ambient-occlusion on|off`, `detail-textures on|off`, `bicubic on|off`, `specular-aa <0-8>`, `temporal-noise on|off`, `object-motion on|off`, `indirect-strength <0-8>`, `occlusion-strength <0-1>`, `occlusion-radius <10-400>` and `occlusion-thin <0-4>` for comparisons; `live_status` reports `ambient_occlusion`, `temporal_noise` and `object_motion`.

`[Lighting] ReflectionFilter = 1` uses a half-resolution filtered scene source at reflection hits in supported Sikkmod v3 materials. The original SSR trace, mask and environment reflection stay in use. Set it to `0` for the original sampling.

`[Lighting] ScreenReflections = 1` enables the experimental scene-wide opaque SSR (off by default, strength up to 2). The G-buffer records the specular map's colour and gloss. Opaque materials with no specular map use a weak, rough dielectric response. The pass traces against Sikkmod's packed depth at half resolution, filters reflected detail according to roughness and reconstructs the reflection at full resolution before FSR. Supported opaque environment shaders keep their cubemap and use the new SSR. Glass and unrecognized legacy reflection shaders keep Sikkmod's reflections. Live: `screen-reflections on|off`.

`[RayTracing] Reflections = 1` uses reprojected DXR hits for opaque world reflections. SSR fills missing or unreliable hits and supplies the current pose of visible characters. Near-camera skeletal surfaces (arms and weapons within 80 cm of view depth) retain native lighting and are excluded from both the reflection receivers and SSR hits. The composite uses the receiving material's specular colour and gloss. Visible hits can read the lit scene colour. With `LampLight = 1`, hidden hits use diffuse textures and UVs matched to the depth geometry, geometric normals and native point, spot and cube-projector lights. Projectors use their own textures and transforms. Unmatched or unreadable diffuse textures use neutral reflectance. `LampShadows = 1` traces 256x256 cube faces for up to four selected lamps. The rays test alpha masks up to 512 texels per side. These options require FSR and the matching DXR helper. Use `rt-reflections`, `rt-lamp-shadows` or `rt-lamp-light` followed by `on` or `off`. `rt-view 5` shows DXR radiance before mixing.

The lamps for the rays come from a level registry: every lamp the game draws stays known while the level is loaded, and up to 48 whose reach comes within `[RayTracing] LightRadius` (3000 units) of the eye light the hits, also out of view. A kept lamp the game stops drawing while surfaces in its reach are on screen is treated as switched off after six frames. Reflections out of view are lit from the world (diffuse map, native ambient, lamps with shadow rays) rather than from a cache of earlier frames, and the world light is scaled to the screen's brightness measured on hits that are both on screen and rebuilt. The log's `stage=rt-lights` line counts the registry. `LightScan = 1` (or the bridge's `rt-light-scan`, MCP `live_rt_light_scan`) searches the game's memory for the engine's own lamp list using the kept lamps' positions, and logs `stage=light-scan-*` lines: where the positions are, the structure fields around them (radius, colour), the arrays and lists that hold the lamp objects, and their roots in the images.

### ReShade FX effects

`[Effects] Enabled = 1` runs ReShade FX effects of your own inside the frame, before the HUD and FSR, with Sikkmod's depth. The plugin compiles the `.fx` files listed in `Effects` from `ShaderPath` at run time with ReShade's own compiler (`external/reshadefx`, BSD 3-clause) to SPIR-V and runs them on DXVK's Vulkan device and queue, so effects that need compute shaders work although the game is Direct3D 9 (ReShade itself would run them in its D3D9 mode, without compute). No effect files are part of this package. The runtime (`src/fx_runtime.hpp`) follows ReShade's: textures shared between effects by name, `COLOR` as a copy of the scene before each technique and after every pass that draws into it, render target and compute passes, storage textures, mipmaps, the special uniforms effects use (frame count, frame time, timer, random, ping-pong, date), and effect settings as specialization constants, as ReShade's performance mode makes them. Stencil passes are not supported.

`DEPTH` is Sikkmod's packed depth turned into a float that ReShade's linearisation reads back with `RESHADE_DEPTH_INPUT_IS_REVERSED=0` and `RESHADE_DEPTH_LINEARIZATION_FAR_PLANE = FarPlane` (20000 game units); the plugin sets these definitions. `FovDefinition` names the definition that gets the camera's vertical field of view (iMMERSE reads `_MARTYSMODS_GLOBAL_FOV`). `[Effects.Values]` replaces effect settings by name. With `ReplaceIndirectLight = 1` our indirect light and ambient occlusion (and with them the skin scatter, which runs in their pass) are off while the effects run.

`Effects` run on the render-size scene before FSR (lighting, AO, reflections, bloom, colour); `AfterUpscale` runs a second, separate list on FSR's output (or the CAS result) before the HUD, for what FSR's temporal accumulation would smear (sharpening, film grain). Each list has its own runtime, so an effect that reads LAUNCHPAD's textures needs LAUNCHPAD in its own list; when upscaling, the second list gets no depth (it reads as the far plane). When an effect compiles, the log lists its settings with their defaults (`setting NAME = ...`).

The first frame starts compiling in the background (a few seconds for iMMERSE LAUNCHPAD and RTGI); the log shows `stage=effects` lines with each effect's techniques and passes, or the compiler's errors. A change of the render size reloads the effects. Live: `effects on|off|reload` (MCP `live_set_effects`; reload reads `[Effects]` and `[Effects.Values]` from the ini again), `effects-list before|after a.fx, b.fx` (MCP `live_set_effect_list`), which replaces a list and reloads it, logging the line to keep in the ini, and `effects-set NAME value` (MCP `live_set_effect_value`), which reloads both lists with the new value and logs the line to keep in `[Effects.Values]`; no value returns the setting to the effect's default. `live_status` reports `effects` and `effects_after_upscale` (`off`, `loading`, `on`, `failed`) and `effect_passes`.

Effects that rely on ReShade add-ons (`.addon32` DLLs, which need ReShade itself) only partly work or not at all: iMMERSE LUTMANAGER gets its LUT and RELIGHT its lights from their add-ons, REGRADE+ edits its curves in one; mouse and overlay uniforms read zero.

`tests/fx_runtime_test.cpp` runs effects through the runtime on a plain Vulkan device (lavapipe with the validation layer in Docker) with a synthetic scene and checks the result; `tools/fx_probe/fx_probe.cpp` prints what an effect needs from a runtime. `tests/fx_effects_wine_test.cpp` does the same through a D3D9 device of DXVK under Wine (32-bit lavapipe from Mesa 25; Wine 8 needs DXVK 2.x, which hands out Vulkan images for textures only).

### Volumetric clouds

Set `[VolumetricClouds] Enabled = 1` or press `Ctrl+Shift+F6` in game. With Sikkmod v3, the effect runs in the original sky and skybox material draws, so the game's geometry and depth testing govern visibility through windows and between buildings. The clouds use FusionFix's coverage and Worley noise, fair-weather density field and multiple-scattering lighting. The sky material's color provides the local palette. `Coverage = 0.4` and `Opacity = 1` control how much sky the clouds cover and how strongly they blend over it. `volumetric-clouds-active` in the log names the first affected draw for each sky material.

`live_set_volumetric_clouds` changes `enabled`, `coverage` and `opacity` individually or together. The changes apply at the next frame boundary for the running game. Read the applied settings in `live_status` under `volumetric_clouds`.

### Static decal highlights

With ray tracing and local lighting active, `[RayTracing] SurfaceMarks = 1` adds a drying highlight to compact, depth-tested quads matching the multiplicative decal material. The native draw retains its texture. A mark must stay on the same plane for two frames. The renderer keeps 64 records, shades up to eight fresh marks and lets the film dry over at most 22 seconds. The material response uses receiver roughness. The footprint is an inscribed disc, so some texture cutouts can receive a highlight. Skinned, clipped non-quad and moving effects are outside this heuristic. This option defaults to off.
