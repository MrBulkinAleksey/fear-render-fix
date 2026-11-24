# /// script
# requires-python = ">=3.10"
# dependencies = ["mcp==1.30.0", "numpy>=2,<3"]
# ///

"""Prepare reference depth and camera-only motion vectors from diagnostic captures."""

import argparse
import json
import math
import re
from dataclasses import dataclass
from pathlib import Path
from struct import pack, unpack_from

import numpy as np
from mcp.server.fastmcp.exceptions import ToolError

from mcp_server import read_log, select_capture


@dataclass(frozen=True)
class Camera:
    view_projection: np.ndarray
    eye: np.ndarray
    z_from_w: float
    z_intercept: float
    near: float
    far: float | None
    vertical_fov_radians: float

    def summary(self) -> dict:
        return {
            "eye": self.eye.tolist(),
            "near": self.near,
            "far": self.far,
            "vertical_fov_degrees": math.degrees(self.vertical_fov_radians),
            "infinite_far_plane": self.far is None,
        }


def transform_rows(capture: dict, name: str, count: int) -> np.ndarray:
    rows = sorted((row for row in capture["geometry_transforms"] if row["name"] == name),
                  key=lambda row: int(row["register"]))
    registers = [int(row["register"]) for row in rows]
    if len(rows) != count or registers != list(range(registers[0], registers[0] + count)):
        raise ValueError(f"Capture is missing the {name} matrix")
    array = np.array([[float(value) for value in row["value"].split(",")] for row in rows])
    if array.shape != (count, 4) or not np.isfinite(array).all():
        raise ValueError(f"Capture has invalid {name} constants")
    return array


def recover_camera(capture: dict) -> Camera:
    object_to_clip = transform_rows(capture, "object-to-clip", 4)
    object_to_world = np.vstack((transform_rows(capture, "object-to-world", 3), [0, 0, 0, 1]))
    view_projection = np.linalg.solve(object_to_world.T, object_to_clip.T).T
    x, y, z, w = view_projection
    forward = w[:3]
    forward_squared = np.dot(forward, forward)
    if forward_squared <= 1e-12:
        raise ValueError("Capture does not contain a perspective camera")
    forward_scale = math.sqrt(forward_squared)
    z_from_w = float(np.dot(z[:3], forward) / forward_squared)
    z_intercept = float(z[3] - z_from_w * w[3])
    if z_from_w < 1 - 1e-6 or z_intercept >= 0 or np.linalg.norm(z[:3] - z_from_w * forward) > 1e-4:
        raise ValueError("Capture does not use the supported standard D3D perspective depth")

    vertical = y[:3] - (np.dot(y[:3], forward) / forward_squared) * forward
    if np.linalg.norm(vertical) <= 1e-8:
        raise ValueError("Capture has a degenerate vertical projection")
    eye = np.linalg.solve(view_projection[[0, 1, 3], :3], -view_projection[[0, 1, 3], 3])
    near = -z_intercept / (z_from_w * forward_scale)
    far = None if abs(z_from_w - 1) <= 1e-6 else -z_intercept / ((z_from_w - 1) * forward_scale)
    return Camera(view_projection, eye, z_from_w, z_intercept, near, far,
                  2 * math.atan2(forward_scale, float(np.linalg.norm(vertical))))


def capture_bitmap(log: Path, capture: dict, role: str) -> np.ndarray:
    filenames = [item.get("file", "") for item in capture["snapshots"] if item["role"] == role]
    expected = rf"FEAR\.RenderDiagnostics\.capture-\d+-{capture['id']}-{re.escape(role)}\.bmp"
    if len(filenames) != 1 or not re.fullmatch(expected, filenames[0]):
        raise ValueError(f"Capture has no saved {role} bitmap")
    blob = log.with_name(filenames[0]).read_bytes()
    if len(blob) < 54:
        raise ValueError(f"Incomplete {role} bitmap")
    signature, size, _, _, offset, header, width, height, planes, bits, compression = unpack_from(
        "<2sIHHIIiiHHI", blob)
    if (signature != b"BM" or size != len(blob) or offset < 54 or header != 40 or
            planes != 1 or bits != 32 or compression != 0 or width <= 0 or height >= 0 or
            -width * height > 4096 * 4096 or offset + width * -height * 4 != len(blob)):
        raise ValueError(f"Unexpected {role} bitmap layout")
    return np.frombuffer(blob, dtype=np.uint8, offset=offset).reshape(-height, width, 4)


def captured_scale(capture: dict) -> float | None:
    values = {entry["name"]: entry["value"] for entry in capture["depth_constants"]}
    if "clip-depth-scale" not in values:
        return None
    scale = float(values["clip-depth-scale"])
    if not math.isfinite(scale) or scale <= 0:
        raise ValueError("Sikkmod returned an invalid depth scale")
    if "clip-depth-inverse-scale" in values:
        inverse = float(values["clip-depth-inverse-scale"])
        if not math.isclose(scale * inverse, 1.0, rel_tol=1e-3):
            raise ValueError("The captured encoder and decoder depth scales disagree")
    return scale


def decode_depth(bgra: np.ndarray, camera: Camera, scale: float) -> tuple[np.ndarray, np.ndarray]:
    # D3D9 BGRA bytes are UNORM samples in the shader. Alpha is the shadow stencil mask.
    code = ((bgra[..., 2].astype(np.uint32) << 16) |
            (bgra[..., 1].astype(np.uint32) << 8) | bgra[..., 0])
    clip_z = code * (scale / (255 * 65536))
    clip_w = (clip_z - camera.z_intercept) / camera.z_from_w
    z = np.divide(clip_z, clip_w, out=np.zeros_like(clip_z), where=clip_w > 0)
    valid = (code != 0) & (clip_w > 0) & (z >= 0) & (z <= 1)
    return np.where(valid, z, 1.0).astype(np.float32), valid


def camera_motion(depth: np.ndarray, valid: np.ndarray, current: Camera, previous: Camera) -> tuple[np.ndarray, np.ndarray]:
    height, width = depth.shape
    to_previous_clip = np.linalg.solve(current.view_projection.T, previous.view_projection.T).T
    # D3D9 centers the first pixel at integer screen coordinates. Motion is measured in render pixels.
    x = np.arange(width, dtype=np.float64)[None, :]
    x_ndc = x * (2.0 / width) - 1
    motion = np.zeros((height, width, 2), dtype=np.float32)
    reprojection_valid = np.zeros((height, width), dtype=bool)
    for start in range(0, height, 64):
        end = min(start + 64, height)
        y = np.arange(start, end, dtype=np.float64)[:, None]
        y_ndc = 1 - y * (2.0 / height)
        z = depth[start:end]
        old_x, old_y, _, old_w = [a * x_ndc + b * y_ndc + c * z + d for a, b, c, d in to_previous_clip]
        usable = valid[start:end] & (old_w > 1e-6)
        np.divide(old_x, old_w, out=old_x, where=usable)
        np.divide(old_y, old_w, out=old_y, where=usable)
        old_x = (old_x + 1) * (width / 2)
        old_y = (1 - old_y) * (height / 2)
        motion[start:end, :, 0] = np.where(usable, old_x - x, 0)
        motion[start:end, :, 1] = np.where(usable, old_y - y, 0)
        reprojection_valid[start:end] = usable
    return motion, reprojection_valid


def load_capture(log: Path, capture_id: int | None = None) -> dict:
    _, captures = read_log(log)
    if capture_id is None:
        captures = [capture for capture in captures if capture["boundary"] != "fsr-live"]
    capture = select_capture(captures, capture_id)
    if capture is None:
        raise ValueError(f"No completed capture in {log}")
    return capture


def frame_inputs(log: Path, capture: dict, camera: Camera,
                 scale: float | None) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    sample = capture["depth_sample"] or {}
    if scale is None or sample.get("match") != "sikkmod-shadow-blur" or sample.get("srgb") != "0":
        raise ValueError("Export needs the verified Sikkmod depth decoder and its captured scale")
    packed = capture_bitmap(log, capture, "depth")
    color = capture_bitmap(log, capture, "scene-copy")
    if packed.shape != color.shape:
        raise ValueError("Color and depth dimensions do not match")
    depth, valid = decode_depth(packed, camera, scale)
    if not valid.any():
        raise ValueError("No valid geometry depth after decoding")
    return color[..., 2::-1], depth, valid


def write_replay(path: Path, current: Camera, previous: Camera, color: np.ndarray, depth: np.ndarray,
                 motion: np.ndarray, previous_color: np.ndarray, previous_depth: np.ndarray) -> tuple[int, int]:
    height, width = depth.shape
    output_width, output_height = (width * 3 + 1) // 2, (height * 3 + 1) // 2
    if previous_depth.shape != depth.shape or max(output_width, output_height) > 4096:
        raise ValueError("Replay requires matching input sizes and a Quality output of at most 4096x4096")
    if ((current.far is None) != (previous.far is None) or not math.isclose(current.near, previous.near, rel_tol=0.01)
            or not math.isclose(current.vertical_fov_radians, previous.vertical_fov_radians, rel_tol=0.01)
            or (current.far is not None and not math.isclose(current.far, previous.far, rel_tol=0.01))):
        raise ValueError("Replay requires matching camera projection parameters")

    zero_motion = np.zeros_like(motion)
    # A two-frame dispatch smoke test uses nominal timing and the captured, unjittered pixels.
    with path.open("wb") as stream:
        stream.write(pack("<8s4I4f", b"FEARFSR1", width, height, output_width, output_height,
                          current.near, current.far or 0.0, current.vertical_fov_radians, 1000.0 / 60))
        for rgb, z, vectors in ((previous_color, previous_depth, zero_motion), (color, depth, motion)):
            rgba = np.empty((height, width, 4), dtype=np.uint8)
            rgba[..., :3] = rgb
            rgba[..., 3] = 255
            rgba.tofile(stream)
            z.astype("<f4", copy=False).tofile(stream)
            np.clip(vectors, (-width, -height), (width, height)).astype("<f4", copy=False).tofile(stream)
    return output_width, output_height


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--capture", type=int)
    parser.add_argument("--previous", type=Path, help="Log supplying the previous camera for reprojection")
    parser.add_argument("--previous-capture", type=int)
    export = parser.add_mutually_exclusive_group()
    export.add_argument("--output", type=Path, help="Write color, depth, motion and validity masks to a .npz archive")
    export.add_argument("--replay", type=Path, help="Write two frames for FEAR.FsrReplay.exe to a .ffsr file")
    args = parser.parse_args()

    try:
        capture = load_capture(args.log, args.capture)
        current = recover_camera(capture)
        scale = captured_scale(capture)
        report = {"capture": capture["id"], "camera": current.summary(), "clip_depth_scale": scale}
        previous = None
        previous_capture = None
        if args.previous:
            previous_capture = load_capture(args.previous, args.previous_capture)
            previous = recover_camera(previous_capture)
            report["camera_translation"] = float(np.linalg.norm(current.eye - previous.eye))
        if args.output or args.replay:
            output = args.output or args.replay
            suffix = ".ffsr" if args.replay else ".npz"
            if output.suffix.lower() != suffix or previous is None:
                raise ValueError(f"Export requires a {suffix} output and a previous frame")
            color, depth, valid = frame_inputs(args.log, capture, current, scale)
            height, width = depth.shape
            if not any(item["role"] == "depth" and (item["width"], item["height"]) == (width, height)
                       for item in previous_capture["snapshots"]):
                raise ValueError("The previous frame must use the same depth resolution")
            motion, reprojection_valid = camera_motion(depth, valid, current, previous)
            if args.replay:
                previous_color, previous_depth, _ = frame_inputs(args.previous, previous_capture, previous,
                                                                 captured_scale(previous_capture))
                w, h = write_replay(output, current, previous, color, depth, motion, previous_color, previous_depth)
                report.update(replay_width=w, replay_height=h)
            else:
                np.savez(output, color=color, depth=depth, motion=motion, valid_depth=valid,
                         valid_motion=reprojection_valid, view_projection=current.view_projection)
            report.update(width=width, height=height, valid_depth=int(valid.sum()),
                          valid_motion=int(reprojection_valid.sum()), output=str(output))
        print(json.dumps(report, indent=2))
    except (OSError, ValueError, KeyError, ToolError, np.linalg.LinAlgError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
