"""DXC compilation and constant-output checks shared by the shader regressions."""

from pathlib import Path
import re
import shutil
import subprocess


REPO = Path(__file__).resolve().parents[2]
PROBES = REPO / "tools/shaders/probes"
OUTPUT = REPO / "build/shader-regressions"
DXC_DIR = REPO / "3rdparty/dxc_2026_02_20"
DXC = DXC_DIR / "bin/x64/dxc.exe"


def compile_shader(source: Path, target: Path, profile: str, *flags: str) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    command = [str(DXC), str(source), "-T", profile, "-E", "main", "-O3",
               "-I", str(REPO / "shaders"), "-I", str(REPO / "source/runtime/render/shaderheaders"),
               *flags]
    if target.suffix == ".spv":
        command += ["-DVULKAN=1", "-spirv", "-fspv-target-env=vulkan1.3", "-fvk-use-dx-layout"]
    else:
        command += ["-DDXIL=1"]
    result = subprocess.run([*command, "-Fo", str(target)], capture_output=True, text=True, errors="replace")
    diagnostics = result.stdout + result.stderr
    target.with_suffix(target.suffix + ".log").write_text(diagnostics, encoding="utf-8")
    if result.returncode:
        raise RuntimeError(f"{source.name} ({profile})\n{diagnostics}")
    if target.suffix == ".spv":
        validator = shutil.which("spirv-val")
        if validator is None:
            raise RuntimeError("spirv-val must be on PATH for Vulkan shader validation")
        subprocess.run([validator, "--target-env", "vulkan1.3", "--scalar-block-layout", str(target)],
                       check=True)


def compile_pair(source: Path, dxil: Path, spirv: Path, stage: str = "ps") -> None:
    flags = ["-all-resources-bound", "-I", str(DXC_DIR / "inc"), "-I", str(DXC_DIR / "inc/hlsl")]
    compile_shader(source, dxil, f"{stage}_6_8", *flags, "-Qstrip_debug", "-Qstrip_reflect")
    # Pixel and compute probes use the compiler's default descriptor set (0).
    compile_shader(source, spirv, f"{stage}_6_7", *flags, "-fspv-preserve-interface")


def output_constants(dxil: Path, dump: Path) -> list[float]:
    assembly = subprocess.check_output([str(DXC), "-dumpbin", str(dxil)], text=True)
    dump.write_text(assembly, encoding="utf-8")
    operands = re.findall(r"call void @dx\.op\.storeOutput\.f32\([^\n]*, float ([^ )]+)\)", assembly)
    return [float(value) for value in operands]
