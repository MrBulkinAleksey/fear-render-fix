#!/usr/bin/env sh
set -eu
cd "$(dirname "$0")"
mkdir -p build dist

# The Windows SDK job supplies this ps_3_0 binary to the cross-build. With fxc on PATH it can be produced directly.
if [ -n "${FEAR_INDIRECT_PSO:-}" ]; then
    indirect_pso=$FEAR_INDIRECT_PSO
else
    indirect_pso=build/IndirectLight.pso
    fxc /nologo /T ps_3_0 /E IndirectLight /O3 /Fo "$indirect_pso" src/indirect_light.hlsl
fi
python3 tools/embed_pixel_shader.py "$indirect_pso" build/indirect_composite_bytecode.hpp IndirectLightPixelShader
if [ -z "${FEAR_SHADER_DIR:-}" ]; then
    fxc /nologo /T ps_3_0 /E VolumetricSmoke /O3 /Fo build/VolumetricSmoke.pso src/volumetric_smoke.hlsl
    fxc /nologo /T ps_3_0 /E SmokePlume /O3 /Fo build/SmokePlume.pso src/smoke_plume.hlsl
    fxc /nologo /T ps_3_0 /E SmokeDeposit /O3 /Fo build/SmokeDeposit.pso src/smoke_gpu.hlsl
    fxc /nologo /T ps_3_0 /E SmokeIlluminate /O3 /Fo build/SmokeIlluminate.pso src/smoke_gpu.hlsl
    fxc /nologo /T ps_3_0 /E SmokeHalf /O3 /Fo build/SmokeHalf.pso src/smoke_gpu.hlsl
    fxc /nologo /T ps_3_0 /E SmokeResolve /O3 /Fo build/SmokeResolve.pso src/smoke_gpu.hlsl
fi
python3 tools/embed_pixel_shader.py "${FEAR_SHADER_DIR:-build}/VolumetricSmoke.pso" build/volumetric_smoke_bytecode.hpp SmokeBytecode
python3 tools/embed_pixel_shader.py "${FEAR_SHADER_DIR:-build}/SmokePlume.pso" build/smoke_plume_bytecode.hpp PlumeBytecode
python3 tools/embed_pixel_shader.py "${FEAR_SHADER_DIR:-build}/SmokeDeposit.pso" build/smoke_deposit_bytecode.hpp SmokeDepositBytecode
python3 tools/embed_pixel_shader.py "${FEAR_SHADER_DIR:-build}/SmokeIlluminate.pso" build/smoke_illuminate_bytecode.hpp SmokeIlluminateBytecode
python3 tools/embed_pixel_shader.py "${FEAR_SHADER_DIR:-build}/SmokeHalf.pso" build/smoke_half_bytecode.hpp SmokeHalfBytecode
python3 tools/embed_pixel_shader.py "${FEAR_SHADER_DIR:-build}/SmokeResolve.pso" build/smoke_resolve_bytecode.hpp SmokeResolveBytecode

# The SSR passes and the contact and lamp shadows, compiled by the same job: their headers in src/ rebuilt from them
if [ -n "${FEAR_SHADER_DIR:-}" ]; then
    python3 tools/embed_pixel_shader.py "$FEAR_SHADER_DIR/ReflectionTrace.pso" build/reflection_trace.hpp ReflectionTracePixelShader
    python3 tools/embed_pixel_shader.py "$FEAR_SHADER_DIR/ReflectionComposite.pso" build/reflection_composite.hpp \
        ReflectionCompositePixelShader
    { cat build/reflection_trace.hpp; tail -n +4 build/reflection_composite.hpp; } > src/screen_reflections_bytecode.hpp
    python3 tools/embed_contact_shader.py "$FEAR_SHADER_DIR/ContactVisibility.pso" src/contact_shadow_bytecode.hpp
    python3 tools/embed_pixel_shader.py "$FEAR_SHADER_DIR/VolumetricClouds.pso" build/volumetric_clouds.hpp CloudBytecode
    python3 tools/embed_pixel_shader.py "$FEAR_SHADER_DIR/VolumetricCloudsOverlay.pso" build/volumetric_clouds_overlay.hpp CloudOverlayBytecode
    { cat build/volumetric_clouds.hpp; tail -n +4 build/volumetric_clouds_overlay.hpp; } > src/volumetric_clouds_bytecode.hpp
    python3 tools/embed_pixel_shader.py "$FEAR_SHADER_DIR/FearInputDecode.pso" build/fear_input_decode.hpp FearInputDecodeBytecode
    python3 tools/embed_pixel_shader.py "$FEAR_SHADER_DIR/FearInputEncode.pso" build/fear_input_encode.hpp FearInputEncodeBytecode
    python3 tools/embed_pixel_shader.py "$FEAR_SHADER_DIR/FearRtGbufferPack.pso" build/fear_rt_gbuffer_pack.hpp FearRtGbufferPackBytecode
    { cat build/fear_input_decode.hpp; tail -n +4 build/fear_input_encode.hpp; tail -n +4 build/fear_rt_gbuffer_pack.hpp; } > build/fear_input_decode_bytecode.hpp
    python3 tools/embed_contact_shader.py --lamp "$FEAR_SHADER_DIR/LampVisibility.pso" src/lamp_shadow_bytecode.hpp
fi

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
    -Wno-unused-command-line-argument -Ibuild -Ibuild/include -isystem external/dx12-render-helper/include -shared src/main.cpp \
    -luser32 -lgdi32 -lws2_32 -o build/FEAR.RenderFix.asi

python3 - <<'PY'
import os
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile

with ZipFile("dist/FEAR.RenderFix.zip", "w", ZIP_DEFLATED) as package:
    package.write("build/FEAR.RenderFix.asi", "plugins/FEAR.RenderFix.asi")
    package.write("FEAR.RenderFix.ini", "plugins/FEAR.RenderFix.ini")
    package.write("README.md", "README.md")
    package.write("LICENSE-CAS.txt", "LICENSE-CAS.txt")
    fsr_dir = os.environ.get("FEAR_FSR_REPLAY_DIR")
    if fsr_dir:
        root = Path(fsr_dir)
        for item in sorted(root.rglob("*")):
            if not item.is_file() or item.name == "README.md":
                continue
            rel = item.relative_to(root).as_posix()
            package.write(item, f"plugins/fsr/{rel}")
    shaders_dir = os.environ.get("FEAR_GAME_SHADERS_DIR")
    if shaders_dir:
        root = Path(shaders_dir)
        for fxo in sorted(root.rglob("*.fxo")):
            rel = fxo.relative_to(root).as_posix()
            package.write(fxo, f"fear_shaders/{rel}")
PY
