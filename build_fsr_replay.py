import shutil
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory
from urllib.request import urlopen
from zipfile import ZIP_DEFLATED, ZipFile


SDK_COMMIT = "7539ae8b6568ad29ed78a753404351daf3b5cca7"  # AMD FSR SDK v2.4.0
SDK_URL = f"https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/{SDK_COMMIT}/Kits/FidelityFX"
HEADERS = (
    "api/include/ffx_api.h",
    "api/include/ffx_api_types.h",
    "api/include/dx12/ffx_api_dx12.h",
    "upscalers/include/ffx_upscale.h",
    "framegeneration/include/ffx_framegeneration.h",
    "framegeneration/include/ffx_framegeneration_api_types.h",
)
RUNTIME = ("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll")


def fetch(root: Path, name: str) -> Path:
    target = root / name
    target.parent.mkdir(parents=True, exist_ok=True)
    temporary = target.with_suffix(target.suffix + ".download")
    with urlopen(f"{SDK_URL}/{name}", timeout=45) as response, temporary.open("wb") as output:
        shutil.copyfileobj(response, output)
    temporary.replace(target)
    return target


def main() -> None:
    repo = Path(__file__).resolve().parent
    output = repo / "build" / "fsr-replay"
    sdk = output / "sdk"
    for header in HEADERS:
        fetch(sdk, header)
    notice = fetch(sdk, "docs/license.md")
    dlls = [fetch(sdk, f"signedbin/{name}") for name in RUNTIME]
    for dll in dlls:
        with dll.open("rb") as file:
            if file.read(2) != b"MZ":
                raise ValueError(f"Expected a signed Windows DLL at {dll}")

    # The helper's compute passes around FSR, from the Windows SDK's fxc
    fxc = shutil.which("fxc")
    if not fxc:
        raise FileNotFoundError("fxc.exe from the Windows SDK is not on PATH")
    shaders = []
    for entry in ("Prepare", "Finish", "Stretch"):
        header = output / f"{entry}.h"
        subprocess.run([fxc, "/nologo", "/T", "cs_5_0", "/E", entry, "/O3", "/WX", "/Vn", f"{entry}Shader",
                        "/Fh", str(header), str(repo / "src/fsr_prepare.hlsl")], check=True)
        shaders.append(header.read_text())
    (output / "fsr_prepare.h").write_text("#pragma once\n" + "\n".join(shaders))

    # The ray-traced passes: inline ray queries need shader model 6.5, so dxc from the same Windows SDK (it signs
    # the DXIL with the dxil.dll beside it)
    dxc = shutil.which("dxc")
    if not dxc:
        raise FileNotFoundError("dxc.exe from the Windows SDK is not on PATH")
    traced = []
    for entry in ("Fog", "BuildGrid", "UpdateProbes", "Trace", "FillReflection", "Temporal", "Atrous", "Spatial", "Show", "MarkShadows", "ShadowMaps"):
        header = output / f"rt_{entry}.h"
        subprocess.run([dxc, "-nologo", "-T", "cs_6_5", "-E", entry, "-O3", "-WX", "-Vn", f"Rt{entry}Shader",
                        "-Fh", str(header), str(repo / "src/rt_trace.hlsl")], check=True)
        traced.append(header.read_text())
    (output / "rt_trace.h").write_text("#pragma once\n" + "\n".join(traced))

    executable = output / "FEAR.FsrReplay.exe"
    subprocess.run([
        "cl", "/nologo", "/std:c++20", "/EHsc", "/O2", "/W4", "/utf-8", "/MT",
        f"/I{sdk / 'api/include'}", f"/I{sdk / 'upscalers/include'}", f"/I{sdk / 'framegeneration/include'}",
        f"/I{output}", f"/Fe:{executable}",
        str(repo / "src/fsr_replay.cpp"), "/link", "d3d12.lib", "dxgi.lib",
    ], cwd=output, check=True)

    # Also build the standalone universal dx12-render-helper.exe (DLSS + FSR + FG + DXR + NRD + DLSSNR)
    dx12_helper = repo / "external" / "dx12-render-helper"
    helper_build = repo / "build" / "dx12-render-helper"
    helper_bin = repo / "build" / "dx12-render-helper-bin"
    subprocess.run([
        "python", str(dx12_helper / "build_standalone.py"),
        "--build-dir", str(helper_build),
        "--bin-dir", str(helper_bin),
        "--exe-name", "dx12-render-helper.exe",
    ], check=True)

    archive = repo / "dist" / "FEAR.FsrReplay.zip"
    archive.parent.mkdir(exist_ok=True)
    with ZipFile(archive, "w", ZIP_DEFLATED, compresslevel=3) as package:
        for file in (executable, *dlls):
            package.write(file, file.name)
        for extra in (helper_bin / "dx12-render-helper.exe", *helper_bin.glob("FusionFix.NRD.*")):
            if extra.exists():
                package.write(extra, extra.name)
        package.write(notice, "AMD-FSR-SDK-LICENSE.md")
        package.write(repo / "README.md", "README.md")
    with ZipFile(archive) as package, TemporaryDirectory(prefix="fear-fsr-replay-") as smoke_test:
        if package.testzip() is not None:
            raise ValueError(f"Corrupt file in {archive}")
        package.extractall(smoke_test)
        subprocess.run([str(Path(smoke_test) / executable.name), "--check-runtime"], check=True)


if __name__ == "__main__":
    main()
