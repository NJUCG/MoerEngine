"""Check shader references in the source tree, independent of cached runtime copies."""

import re

from shader_probe import PROBES, REPO


SHADERS = REPO / "shaders"
HEADERS = REPO / "source/runtime/render/shaderheaders"
INCLUDE = re.compile(r'^\s*#\s*include\s*["<]([^">]+)[">]', re.MULTILINE)
ENTRY = re.compile(r"""["'](?:shaders/)?(pipelines/[\w./-]+\.(?:hlsl|rgen|rchit|rmiss))["']""")


def main() -> None:
    # Match exact spelling even on case-insensitive Windows filesystems.
    files = {p.as_posix() for root in (SHADERS, HEADERS, PROBES) for p in root.rglob("*") if p.is_file()}
    errors = []
    includes = entries = 0
    folders = [SHADERS / name for name in ("core", "materials", "pipelines", "features", "test")]
    for folder in [*folders, PROBES]:
        for source in folder.rglob("*"):
            if source.suffix not in {".hlsl", ".hlsli", ".rgen", ".rchit", ".rmiss"}:
                continue
            for name in INCLUDE.findall(source.read_text(encoding="utf-8", errors="replace")):
                includes += 1
                if name.startswith("pipelines/") and not name.endswith(".hlsli"):
                    errors.append(f"{source.relative_to(REPO)} includes a pass entry: {name}")
                elif not any((root / name).as_posix() in files for root in (SHADERS, HEADERS, source.parent)):
                    errors.append(f"{source.relative_to(REPO)} cannot include {name}")

    for folder in (REPO / "source/runtime/render/renderer", REPO / "source/test", PROBES.parent):
        for source in folder.rglob("*"):
            if source.suffix not in {".cpp", ".h", ".py"}:
                continue
            for name in ENTRY.findall(source.read_text(encoding="utf-8", errors="replace")):
                entries += 1
                if (SHADERS / name).as_posix() not in files:
                    errors.append(f"{source.relative_to(REPO)} cannot load {name}")

    if errors:
        raise SystemExit("\n".join(errors))
    print(f"Shader paths passed: {includes} includes and {entries} pipeline entry references.")


if __name__ == "__main__":
    main()
