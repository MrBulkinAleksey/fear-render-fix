# /// script
# requires-python = ">=3.10"
# dependencies = ["mcp==1.30.0"]
# ///

import argparse
import json
import socket
from collections import Counter
from pathlib import Path
from typing import Any, Literal

from mcp.server.fastmcp import FastMCP
from mcp.server.fastmcp.exceptions import ToolError
from mcp.types import ToolAnnotations

LIVE_LOG_BYTES = 1024 * 1024
LIVE_BMP_BYTES = 4096 * 4096 * 4 + 54
LIVE_ARTIFACTS = ((1, "depth"), (2, "scene-copy"), (4, "final"), (8, "upscaled"))
LIVE_SNAPSHOT_MASK = sum(bit for bit, _ in LIVE_ARTIFACTS)


def decode_format(value: str) -> str:
    code = int(value, 16)
    names = {21: "A8R8G8B8", 22: "X8R8G8B8", 71: "D32", 75: "D24S8", 77: "D24X8", 80: "D16", 114: "R32F"}
    if code in names:
        return names[code]
    fourcc = code.to_bytes(4, "little")
    if all(32 <= char < 127 for char in fourcc):
        return fourcc.decode("ascii")
    return value


def read_log(path: Path) -> tuple[list[dict], list[dict]]:
    status = []
    captures = []
    current = None
    try:
        with path.open(encoding="ascii", errors="replace") as log:
            for line in log:
                if not line.endswith("\n") or " [Render] " not in line:
                    continue
                time, record = line.rstrip().split(" [Render] ", 1)
                kind, *fields = record.split()
                values = dict(field.split("=", 1) for field in fields if "=" in field)
                if kind in ("status", "error"):
                    status.append(dict(values, type=kind, time=time.strip("[]")))
                elif kind == "capture-begin":
                    current = {"id": int(values["id"]), "boundary": values["boundary"], "events": [],
                               "depth_sample": None, "depth_constants": [], "geometry_transforms": [], "snapshots": []}
                elif kind == "event" and current is not None:
                    for key in ("index", "slot", "width", "height", "multisample"):
                        values[key] = int(values[key])
                    values["format_name"] = decode_format(values["format"])
                    current["events"].append(values)
                elif kind == "depth-sample" and current is not None:
                    current["depth_sample"] = values
                elif kind == "depth-constant" and current is not None:
                    current["depth_constants"].append(values)
                elif kind == "geometry-transform" and current is not None:
                    current["geometry_transforms"].append(values)
                elif kind == "snapshot" and current is not None:
                    for key in ("width", "height"):
                        values[key] = int(values[key])
                    values["format_name"] = decode_format(values["format"])
                    current["snapshots"].append(values)
                elif kind == "capture-end" and current is not None:
                    if current["id"] == int(values["id"]) and len(current["events"]) == int(values["events"]):
                        current["dropped"] = int(values["dropped"])
                        captures.append(current)
                    current = None
    except FileNotFoundError as error:
        raise ToolError(f"Copy FEAR.RenderDiagnostics.log to {path}") from error
    except (OSError, KeyError, ValueError, OverflowError) as error:
        raise ToolError(f"Could not read the diagnostic log at {path}: {error}") from error
    return status, captures


def select_capture(captures: list[dict], capture_id: int | None) -> dict | None:
    if capture_id is None:
        return captures[-1] if captures else None
    for capture in captures:
        if capture["id"] == capture_id:
            return capture
    raise ToolError(f"Capture {capture_id} was not found in the log")


def summarize_capture(capture: dict) -> dict:
    buffers = {}
    for event in capture["events"]:
        resource = event["resource"]
        if resource not in buffers:
            buffers[resource] = {key: event[key] for key in ("width", "height", "format_name", "multisample")}
            buffers[resource].update(kinds=set(), observed_uses=0)
        buffer = buffers[resource]
        buffer["kinds"].add(event["kind"])
        buffer["observed_uses"] += 1

    return {
        "id": capture["id"],
        "boundary": capture["boundary"],
        "dropped": capture["dropped"],
        "event_counts": dict(Counter(event["kind"] for event in capture["events"])),
        "depth_sample": capture["depth_sample"],
        "depth_constants": capture["depth_constants"],
        "geometry_transforms": capture["geometry_transforms"],
        "snapshots": capture["snapshots"],
        "buffers": [dict(buffer, resource=resource, kinds=sorted(buffer["kinds"]))
                    for resource, buffer in buffers.items()],
    }


def live_exchange(port: int, command: str, limit: int) -> bytes:
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
            connection.settimeout(15)
            connection.sendall((command + "\n").encode("ascii"))
            with connection.makefile("rb") as stream:
                header = stream.readline(129)
                if header.startswith(b"ERR ") and header.endswith(b"\n"):
                    raise ToolError(header[4:-1].decode("ascii", errors="replace"))
                if not header.startswith(b"OK ") or not header.endswith(b"\n") or not header[3:-1].isdigit():
                    raise ToolError("Invalid reply from the F.E.A.R. live bridge")
                size = int(header[3:-1])
                if size > limit:
                    raise ToolError("F.E.A.R. returned more data than requested")
                data = stream.read(size)
                if len(data) != size:
                    raise ToolError("Incomplete reply from the F.E.A.R. live bridge")
                return data
    except OSError as error:
        raise ToolError(f"F.E.A.R. live bridge unreachable at 127.0.0.1:{port}: {error}") from error


def live_state(port: int, command: str = "status") -> dict:
    try:
        # Older clients cap the original status response at 512 bytes, so opt in to the extra fields.
        try:
            response = live_exchange(port, "status extended" if command == "status" else command, 1024)
        except ToolError as error:
            if command != "status" or str(error) != "unknown command":
                raise
            response = live_exchange(port, "status", 512)
        state = json.loads(response)
        if not isinstance(state, dict):
            raise ValueError("expected an object")
        for key in ("process_id", "capture_id", "snapshots", "image_size"):
            if type(state[key]) is not int or state[key] < 0:
                raise ValueError(f"invalid {key}")
        if state["capture_state"] not in ("idle", "queued", "capturing") or state["snapshots"] & ~LIVE_SNAPSHOT_MASK:
            raise ValueError("invalid capture state")
        if "contact_shadows" in state:
            if type(state["contact_shadows"]) is not bool:
                raise ValueError("invalid contact_shadows")
            if type(state["contact_shadow_draws"]) is not int or state["contact_shadow_draws"] < 0:
                raise ValueError("invalid contact_shadow_draws")
        light = state.get("contact_shadow_light")
        if light is not None:
            if not isinstance(light, list) or len(light) != 3 or any(type(v) is not int for v in light):
                raise ValueError("invalid contact_shadow_light")
        if "contact_shadow_lights" in state and (type(state["contact_shadow_lights"]) is not int or state["contact_shadow_lights"] < 0):
            raise ValueError("invalid contact_shadow_lights")
        for key in ("indirect_light", "reflection_filter"):
            if key in state and type(state[key]) is not bool:
                raise ValueError(f"invalid {key}")
        if "volumetric_clouds" in state:
            clouds = state["volumetric_clouds"]
            if not isinstance(clouds, dict) or type(clouds.get("enabled")) is not bool:
                raise ValueError("invalid volumetric_clouds")
            for key in ("coverage", "opacity"):
                value = clouds.get(key)
                if type(value) not in (int, float) or not 0 <= value <= 1:
                    raise ValueError(f"invalid volumetric_clouds.{key}")
    except (KeyError, ValueError) as error:
        raise ToolError(f"Invalid F.E.A.R. live status: {error}") from error
    return state


def create_server(log_path: Path, live_port: int = 5052) -> FastMCP:
    server = FastMCP("fear-render-diagnostics")

    @server.tool(annotations=ToolAnnotations(readOnlyHint=True, openWorldHint=False), structured_output=True)
    def capture_summary(capture_id: int | None = None) -> dict[str, Any]:
        """Show ASI startup status and group observed D3D9 resources in a completed capture."""
        status, captures = read_log(log_path)
        capture = select_capture(captures, capture_id)
        return {
            "status": status,
            "capture_ids": [entry["id"] for entry in captures],
            "capture": summarize_capture(capture) if capture else None,
        }

    @server.tool(annotations=ToolAnnotations(readOnlyHint=True, openWorldHint=False), structured_output=True)
    def capture_events(capture_id: int | None = None, offset: int = 0, limit: int = 50) -> dict[str, Any]:
        """Read events in frame order from the selected or latest completed capture."""
        if offset < 0 or not 1 <= limit <= 100:
            raise ToolError("Use offset >= 0 and a limit between 1 and 100")
        _, captures = read_log(log_path)
        capture = select_capture(captures, capture_id)
        if capture is None:
            raise ToolError("No completed capture found. Press Ctrl+Shift+F8 in F.E.A.R. or run Capture-Next-Frame.cmd and return to the game.")
        events = capture["events"]
        next_offset = offset + limit
        return {"id": capture["id"], "events": events[offset:next_offset],
                "next_offset": next_offset if next_offset < len(events) else None}

    @server.tool(annotations=ToolAnnotations(readOnlyHint=True, openWorldHint=False), structured_output=True)
    def live_status() -> dict[str, Any]:
        """Read game process, frame heartbeat, capture state, FSR, contact shadow and volumetric cloud settings."""
        return live_state(live_port)

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_request_capture() -> dict[str, Any]:
        """Queue one render capture in the running game and return immediately. Use live_status to check completion."""
        return live_state(live_port, "capture")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_request_fsr_replay() -> dict[str, Any]:
        """Capture two consecutive gameplay frames and run FSR 3.1 on them. Check completion with live_status and download the result with live_collect."""
        return live_state(live_port, "fsr-replay")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_fsr(enabled: bool) -> dict[str, Any]:
        """Turn FSR on every frame on or off in the running game; it applies at the next frame. The status's fsr field shows the state."""
        return live_state(live_port, "fsr on" if enabled else "fsr off")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_contact_shadows(enabled: bool) -> dict[str, Any]:
        """Turn local contact shadows on or off at the next frame boundary. Read back contact_shadows and contact_shadow_draws via live_status."""
        if "contact_shadows" not in live_state(live_port):
            raise ToolError("The running F.E.A.R. plugin needs an update to control contact shadows over MCP")
        return live_state(live_port, "contact-shadows on" if enabled else "contact-shadows off")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_select_contact_shadow_light(x: int | None = None, y: int | None = None, z: int | None = None) -> dict[str, Any]:
        """Use automatic contact shadows for all compatible lights, or isolate one using its rounded local-light coordinates."""
        position = (x, y, z)
        automatic = all(value is None for value in position)
        if not automatic and any(value is None or not -(1 << 20) <= value < (1 << 20) for value in position):
            raise ToolError("Provide all three light coordinates within the signed 21-bit range, or omit them for automatic mode")
        status = live_state(live_port)
        if "contact_shadow_light" not in status or (automatic and "contact_shadow_lights" not in status):
            raise ToolError("The running F.E.A.R. plugin needs an update to select a contact-shadow light")
        return live_state(live_port, "contact-light all" if automatic else f"contact-light {x} {y} {z}")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_lighting_effect(
        effect: Literal["indirect_light", "reflection_filter", "screen_reflections"], enabled: bool
    ) -> dict[str, Any]:
        """Enable or disable one lighting effect. The applied setting is returned by live_status after the next frame boundary."""
        if effect not in live_state(live_port):
            raise ToolError("The running F.E.A.R. plugin needs an update to control this effect")
        return live_state(live_port, f"{effect.replace('_', '-')} {'on' if enabled else 'off'}")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_effects(enabled: bool = True, reload: bool = False) -> dict[str, Any]:
        """Turn the ReShade FX effects on or off, or reload them (reads [Effects] and [Effects.Values] from the ini again,
        compiles and turns them on). live_status shows effects: off, loading, on or failed, and effect_passes."""
        if "effects" not in live_state(live_port):
            raise ToolError("The running F.E.A.R. plugin needs an update to control the effects")
        command = "effects reload" if reload else f"effects {'on' if enabled else 'off'}"
        return live_state(live_port, command)

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_effect_list(effects: list[str], after_upscale: bool = False) -> dict[str, Any]:
        """Replace the list of ReShade FX effects run before FSR (or, with after_upscale, after it) by these .fx file
        names from the shader folder, in order, and reload it. An empty list runs none."""
        if any(not name or any(c in name for c in "\\/:,\n") for name in effects):
            raise ToolError("Use plain .fx file names from the shader folder")
        if "effects" not in live_state(live_port):
            raise ToolError("The running F.E.A.R. plugin needs an update to change effect lists")
        return live_state(live_port, f"effects-list {'after' if after_upscale else 'before'} {', '.join(effects)}".rstrip())

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_effect_value(name: str, value: str | None = None) -> dict[str, Any]:
        """Set one ReShade FX effect setting by its name (as the log's 'setting NAME = ...' lines list them): a number,
        true/false, or a comma separated list for a vector. Omit value to return to the effect's default. The effects
        reload with it (a few seconds); the log shows the line to keep in [Effects.Values]."""
        if not name or not all(c.isalnum() or c == "_" for c in name):
            raise ToolError("Use the setting's name: letters, digits and _")
        if value is not None and ("\n" in value or len(value) > 255):
            raise ToolError("Use a single-line value")
        if "effects" not in live_state(live_port):
            raise ToolError("The running F.E.A.R. plugin needs an update to set effect values")
        return live_state(live_port, f"effects-set {name} {value or ''}".rstrip())

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_rt_view(view: int) -> dict[str, Any]:
        """Show a ray-traced debug view over FSR's output: 0 off, 1 occlusion on the left half, 2 on the whole frame,
        3 the alignment check (green where the traced scene lies on the depth, red nearer, yellow further, blue no hit),
        4 the traced bounce, 5 reflections. Needs [RayTracing] Enabled and FSR on."""
        if not 0 <= view <= 5:
            raise ToolError("Use a view from 0 to 5")
        status = live_state(live_port)
        if "rt_view" not in status:
            raise ToolError("The running F.E.A.R. plugin needs an update to switch the ray-traced view")
        if status["rt_view"] < 0:
            raise ToolError("Ray tracing is off in the game: [RayTracing] Enabled = 1 and a restart")
        return live_state(live_port, f"rt-view {view}")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_rt_bounce(enabled: bool) -> dict[str, Any]:
        """Use the ray-traced bounce in the game's image (on) or the screen-space one (off). Needs [RayTracing] Enabled,
        FSR on and [Lighting] IndirectLight above 0."""
        status = live_state(live_port)
        if "rt_bounce" not in status:
            raise ToolError("The running F.E.A.R. plugin needs an update to switch the ray-traced bounce")
        if status["rt_bounce"] < 0:
            raise ToolError("Ray tracing is off in the game: [RayTracing] Enabled = 1 and a restart")
        return live_state(live_port, f"rt-bounce {'on' if enabled else 'off'}")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_rt_ao(enabled: bool) -> dict[str, Any]:
        """Use the ray-traced ambient occlusion in the game's image (on) or the screen-space one (off). Needs
        [RayTracing] Enabled, FSR on and [Lighting] AmbientOcclusion above 0."""
        status = live_state(live_port)
        if "rt_ao" not in status:
            raise ToolError("The running F.E.A.R. plugin needs an update to switch the ray-traced occlusion")
        if status["rt_ao"] < 0:
            raise ToolError("Ray tracing is off in the game: [RayTracing] Enabled = 1 and a restart")
        return live_state(live_port, f"rt-ao {'on' if enabled else 'off'}")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_rt_lighting(
        effect: Literal["reflections", "lamp_shadows", "lamp_light", "characters"], enabled: bool
    ) -> dict[str, Any]:
        """Toggle DXR reflections, shadows on native lamps, off-screen lamp lighting of ray hits, or characters and bodies
        in the traced scene."""
        status = live_state(live_port).get(f"rt_{effect}")
        if status not in (0, 1):
            raise ToolError("Enable ray tracing in a game package that supports this effect")
        return live_state(live_port, f"rt-{effect.replace('_', '-')} {'on' if enabled else 'off'}")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_rt_light_scan() -> dict[str, Any]:
        """Search the game's memory for the engine's own lamp list, starting from the level lamps the ray tracing has
        kept (the status field rt_lights_kept; a few dozen give a clear answer). Runs a few seconds in the background;
        rt_light_scan in the status turns to done, and the log's stage=light-scan-* lines give the places of the lamp
        positions, the structure around them, the arrays or lists that hold them and their roots in the images."""
        status = live_state(live_port)
        if "rt_light_scan" not in status:
            raise ToolError("The running F.E.A.R. plugin needs an update for the lamp search")
        if status.get("rt_lamp_light", -1) < 0:
            raise ToolError("Ray tracing is off in the game: [RayTracing] Enabled = 1 and a restart")
        if status["rt_light_scan"] == "running":
            raise ToolError("A lamp search is already running")
        return live_state(live_port, "rt-light-scan")

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_indirect_rays(
        enabled: bool | None = None, length: float | None = None, thickness: float | None = None,
        feedback: float | None = None,
    ) -> dict[str, Any]:
        """Switch the indirect light between rays marched through the depth (on) and taps around the pixel (off), and set
        the rays' length (20-1000 game units), surface thickness (1-100) and feedback of last frame's bounce (0-1).
        Settings left out keep their value only when all three are left out; otherwise give all three."""
        status = live_state(live_port)
        if "indirect_rays" not in status:
            raise ToolError("The running F.E.A.R. plugin needs an update to control the indirect light's rays")
        tune = (length, thickness, feedback)
        if any(value is not None for value in tune):
            if any(value is None for value in tune):
                raise ToolError("Give length, thickness and feedback together")
            if not (20 <= length <= 1000 and 1 <= thickness <= 100 and 0 <= feedback <= 1):
                raise ToolError("Use length 20-1000, thickness 1-100, feedback 0-1")
            status = live_state(live_port, f"indirect-ray {length:g} {thickness:g} {feedback:g}")
        if enabled is not None:
            status = live_state(live_port, f"indirect-rays {'on' if enabled else 'off'}")
        if enabled is None and all(value is None for value in tune):
            raise ToolError("Provide enabled or the three ray settings")
        return status

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_set_volumetric_clouds(
        enabled: bool | None = None, coverage: float | None = None, opacity: float | None = None,
    ) -> dict[str, Any]:
        """Set any of enabled, coverage (0–1), and opacity (0–1) for the running game. Read back in live_status after the next frame."""
        if enabled is None and coverage is None and opacity is None:
            raise ToolError("Provide at least one cloud setting")
        for name, value in (("coverage", coverage), ("opacity", opacity)):
            if value is not None and not 0 <= value <= 1:
                raise ToolError(f"Use {name} between 0 and 1")
        if "volumetric_clouds" not in live_state(live_port):
            raise ToolError("The running F.E.A.R. plugin needs an update to control clouds over MCP")
        switch = "-" if enabled is None else str(int(enabled))
        cover = "-" if coverage is None else str(round(coverage * 1000))
        alpha = "-" if opacity is None else str(round(opacity * 1000))
        return live_state(live_port, f"volumetric-clouds {switch} {cover} {alpha}")

    @server.tool(annotations=ToolAnnotations(readOnlyHint=True, openWorldHint=False), structured_output=True)
    def live_log(source: Literal["render", "dxvk"] = "render", lines: int = 80) -> dict[str, Any]:
        """Read the last lines of the current render diagnostics or DXVK log from the game machine."""
        if not 1 <= lines <= 300:
            raise ToolError("Use 1 to 300 lines")
        payload = live_exchange(live_port, f"log {source}", LIVE_LOG_BYTES)
        return {"source": source, "lines": payload.decode("utf-8", errors="replace").splitlines()[-lines:]}

    @server.tool(annotations=ToolAnnotations(readOnlyHint=True, openWorldHint=False), structured_output=True)
    def live_read_memory(rva: str, size: int = 32) -> dict[str, Any]:
        """Read up to 256 bytes at a hex RVA within the loaded FEAR.exe image and return them as hex."""
        try:
            address = int(rva, 16)
        except ValueError as error:
            raise ToolError("Use a hexadecimal FEAR.exe RVA, for example 0x1000") from error
        if not 0 <= address <= 0xFFFFFFFF or not 1 <= size <= 256:
            raise ToolError("Use a 32-bit RVA and a size between 1 and 256")
        data = live_exchange(live_port, f"memory {address:x} {size}", size)
        if len(data) != size:
            raise ToolError("Unexpected memory read length")
        return {"module": "FEAR.exe", "rva": f"0x{address:X}", "size": size, "hex": data.hex()}

    @server.tool(annotations=ToolAnnotations(destructiveHint=False, openWorldHint=False), structured_output=True)
    def live_collect() -> dict[str, Any]:
        """Download the latest completed capture, BMPs and DXVK log into a session folder beside the configured local log."""
        state = live_state(live_port)
        process_id = state["process_id"]
        capture_id = state["capture_id"]
        if not capture_id:
            raise ToolError("The game has not completed a capture yet")

        directory = log_path.parent / f"live-{process_id}-{capture_id}"
        dxvk_error = None
        try:
            directory.mkdir(parents=True, exist_ok=True)
            render_path = directory / "FEAR.RenderDiagnostics.log"
            render_path.write_bytes(live_exchange(live_port, "log render", LIVE_LOG_BYTES))
            _, captures = read_log(render_path)
            capture = select_capture(captures, capture_id)
            saved = [str(render_path)]
            for bit, role in LIVE_ARTIFACTS:
                if state["snapshots"] & bit:
                    path = directory / f"FEAR.RenderDiagnostics.capture-{process_id}-{capture_id}-{role}.bmp"
                    path.write_bytes(live_exchange(live_port, f"snapshot {capture_id} {role}", LIVE_BMP_BYTES))
                    saved.append(str(path))
            try:
                dxvk = live_exchange(live_port, "log dxvk", LIVE_LOG_BYTES)
            except ToolError as error:
                dxvk_error = str(error)
            else:
                path = directory / "FEAR_d3d9.log"
                path.write_bytes(dxvk)
                saved.append(str(path))
        except OSError as error:
            raise ToolError(f"Could not save the F.E.A.R. capture in {directory}: {error}") from error
        return {"files": saved, "capture": summarize_capture(capture), "dxvk_error": dxvk_error}

    return server


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Diagnose the live F.E.A.R. renderer and read captures over MCP stdio")
    parser.add_argument("--log", type=Path, default=Path(__file__).with_name("log") / "FEAR.RenderDiagnostics.log")
    parser.add_argument("--live-port", type=int, default=5052, help="Local SSH reverse-forward port")
    args = parser.parse_args()
    if not 1 <= args.live_port <= 65535:
        parser.error("--live-port must be between 1 and 65535")
    create_server(args.log.resolve(), args.live_port).run(transport="stdio")
