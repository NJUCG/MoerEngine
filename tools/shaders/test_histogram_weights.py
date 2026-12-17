"""Validate histogram interpolation and compile both exposure histogram producers.

Run with Python and spirv-val on PATH. Numeric checks compile the same pure
weight helper used by Raster and Raytracing; no engine build is required.
"""

if __package__:
    from .shader_probe import OUTPUT, PROBES, REPO, compile_pair, output_constants
else:
    from shader_probe import OUTPUT, PROBES, REPO, compile_pair, output_constants


def main() -> None:
    output = OUTPUT / "histogram"
    dxil = output / "weights-probe-dxil.dxil"
    compile_pair(PROBES / "HistogramBinWeightsRegression.hlsl", dxil, output / "weights-probe-vulkan.spv")
    constants = output_constants(dxil, output / "weights-probe.dxil.txt")
    if constants != [0.0, 64.0, 0.0, 64.0]:
        raise AssertionError(f"Histogram weight, mass or first-moment regression: {constants}")

    producers = {
        "raster": "shaders/pipelines/postprocess/tonemapping/raster/Histogram.comp.hlsl",
        "raytracing": "shaders/pipelines/postprocess/tonemapping/raytracing/Histogram.comp.hlsl",
    }
    for name, source in producers.items():
        compile_pair(REPO / source, output / f"{name}-histogram-dxil.dxil",
                     output / f"{name}-histogram-vulkan.spv", "cs")
    print("Histogram regression passed: integer/fractional weights, first moments and highest-bin mass.")
    print("Compiled the probe and both producers for DXIL/Vulkan; all three SPIR-V modules validated.")


if __name__ == "__main__":
    main()
