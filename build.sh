#!/usr/bin/env sh
set -eu
cd "$(dirname "$0")"
mkdir -p build dist

uv run --with ziglang==0.17.1 python -m ziglang c++ \
    -target x86-windows-gnu -std=c++20 -O2 -Wall -Wextra -Werror \
    -Wno-unused-command-line-argument -shared src/diagnostics.cpp -luser32 -lws2_32 \
    -o build/FEAR.RenderDiagnostics.asi

python3 - <<'PY'
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile

with ZipFile("dist/FEAR.RenderDiagnostics.zip", "w", ZIP_DEFLATED) as package:
    package.write("build/FEAR.RenderDiagnostics.asi", "plugins/FEAR.RenderDiagnostics.asi")
    package.write("FEAR.RenderDiagnostics.ini", "plugins/FEAR.RenderDiagnostics.ini")
    package.writestr("Capture-Next-Frame.cmd", Path("Capture-Next-Frame.cmd").read_text().replace("\n", "\r\n"))
    package.write("README.md", "README.md")
PY
