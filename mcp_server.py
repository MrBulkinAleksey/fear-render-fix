# /// script
# requires-python = ">=3.10"
# dependencies = ["mcp==1.30.0"]
# ///

import argparse
from collections import Counter
from pathlib import Path
from typing import Any

from mcp.server.fastmcp import FastMCP
from mcp.server.fastmcp.exceptions import ToolError
from mcp.types import ToolAnnotations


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


def create_server(log_path: Path) -> FastMCP:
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

    return server


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Read F.E.A.R. render captures over MCP stdio")
    parser.add_argument("--log", type=Path, default=Path(__file__).with_name("log") / "FEAR.RenderDiagnostics.log")
    args = parser.parse_args()
    create_server(args.log.resolve()).run(transport="stdio")
