# F.E.A.R. Render Diagnostics

The first build records Direct3D 9 resource metadata. The target is the original Steam campaign on Windows, using EchoPatch and an app-local x86 DXVK. The plugin observes calls and forwards their original arguments and return values. The capture contains buffer descriptions and addresses for matching within the same capture.

## Install and capture

1. Install EchoPatch and put the x86 DXVK `d3d9.dll` beside `FEAR.exe`.
2. Close F.E.A.R. and extract the release ZIP beside `FEAR.exe`. The plugin goes into `plugins/FEAR.RenderDiagnostics.asi`.
3. Start the campaign and press `Ctrl+Shift+F8` during gameplay. You can also switch to the desktop, run `Capture-Next-Frame.cmd` from the game directory and return to the game. The script queues one capture. The plugin takes it once F.E.A.R. is in the foreground.
4. Retrieve `plugins/FEAR.RenderDiagnostics.log` after the capture completes.
5. The log starts fresh on each launch. Retain a separate copy when comparing two runs. To uninstall, remove `plugins/FEAR.RenderDiagnostics.asi` and `Capture-Next-Frame.cmd` after exiting the game.

Look for `status stage=hooks`, followed by `status stage=present` or `status stage=endscene-fallback`. `status stage=capture-start` identifies the trigger, and `capture-end` indicates a completed capture. Samples of render-target textures use the level-zero surface identity so they can be compared with render-target bindings in the same capture. A sampled color surface can be an RGB-packed depth buffer. Confirm its meaning from the active shader and validate its contents before wiring it to FSR.

## Build and package

Run `sh build.sh` with `uv` and Python 3 installed. It builds a Win32 plugin and produces `dist/FEAR.RenderDiagnostics.zip`.

On GitHub, the **Build Windows package** workflow builds on branch pushes, pull requests and manual runs. Download `FEAR.RenderDiagnostics.zip` from the run's **Artifacts** section.

## MCP tools

Use `uv` as the executable and `run /absolute/path/to/fear-render-fix/mcp_server.py` as its arguments in a stdio MCP client. The server reads `log/FEAR.RenderDiagnostics.log` in the checkout by default. To use another copy, append `--log` and the absolute path. A server running on the Windows machine can point directly to the game's log.

- `capture_summary` reports startup status, capture IDs and observed buffer types and formats.
- `capture_events` returns frame events in order. Use the returned `next_offset` for the next page.
