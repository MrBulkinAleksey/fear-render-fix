#!/usr/bin/env sh
set -eu
cd "$(dirname "$0")"
mkdir -p build dist

# Vulkan headers for the DXVK bridge, pinned to the Vulkan-Headers v1.4.357 release archive
python3 - <<'PY'
import hashlib
import io
import tarfile
from pathlib import Path
from urllib.request import urlopen

url = "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.357.tar.gz"
digest = "7dc0dbcf1d49dd3d7da3761c251c6097dfbaac475321a4a8a99269d3d5abecdc"
target = Path("build/include")
marker = target / ".vulkan-headers"
if not marker.exists() or marker.read_text() != digest:
    with urlopen(url, timeout=60) as response:
        data = response.read()
    if hashlib.sha256(data).hexdigest() != digest:
        raise SystemExit("Vulkan-Headers archive does not match its pinned checksum")
    prefix = "Vulkan-Headers-1.4.357/include/"
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        for member in archive.getmembers():
            name = member.name
            if not member.isfile() or not name.startswith(prefix) or not name.endswith(".h"):
                continue
            relative = Path(name[len(prefix):])
            if relative.parts[0] not in ("vulkan", "vk_video") or ".." in relative.parts:
                continue
            path = target / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(archive.extractfile(member).read())
    marker.write_text(digest)
PY

uv run --with ziglang==0.17.1 python -m ziglang c++ \
    -target x86-windows-gnu -std=c++20 -O2 -Wall -Wextra -Werror \
    -Wno-unused-command-line-argument -Ibuild/include -shared src/diagnostics.cpp -luser32 -lws2_32 \
    -o build/FEAR.RenderDiagnostics.asi

python3 - <<'PY'
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile

with ZipFile("dist/FEAR.RenderDiagnostics.zip", "w", ZIP_DEFLATED) as package:
    package.write("build/FEAR.RenderDiagnostics.asi", "plugins/FEAR.RenderDiagnostics.asi")
    package.write("FEAR.RenderDiagnostics.ini", "plugins/FEAR.RenderDiagnostics.ini")
    package.writestr("Capture-Next-Frame.cmd", Path("Capture-Next-Frame.cmd").read_text().replace("\n", "\r\n"))
    package.write("README.md", "README.md")
    package.write("LICENSE-CAS.txt", "LICENSE-CAS.txt")
PY
