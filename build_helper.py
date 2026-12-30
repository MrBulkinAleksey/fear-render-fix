"""Build the standalone universal dx12-render-helper package for FEAR.RenderFix."""

import subprocess
import sys
from pathlib import Path


def main() -> None:
    repo = Path(__file__).resolve().parent
    helper_repo = repo / "external" / "dx12-render-helper"
    build_dir = repo / "build" / "dx12-render-helper"
    bin_dir = repo / "build" / "dx12-render-helper-bin"
    archive = repo / "dist" / "FEAR.Helper.zip"
    subprocess.run([
        sys.executable,
        str(helper_repo / "build_standalone.py"),
        "--build-dir", str(build_dir),
        "--bin-dir", str(bin_dir),
        "--exe-name", "dx12-render-helper.exe",
        "--zip", str(archive),
    ], check=True)


if __name__ == "__main__":
    main()
