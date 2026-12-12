"""Check the PCSS search/filter regression using the production shader macros.

Run from any directory with Python, DXC and spirv-val available. Outputs go to
build/shader-regressions; this does not build or launch the engine.
"""

if __package__:
    from .shader_probe import OUTPUT, PROBES, REPO, compile_pair, output_constants
else:
    from shader_probe import OUTPUT, PROBES, REPO, compile_pair, output_constants


def main() -> None:
    output = OUTPUT / "pcss"
    dxil = output / "disk-probe-dxil.dxil"
    compile_pair(PROBES / "PcssFullBlockerRegression.hlsl", dxil, output / "disk-probe-vulkan.spv")
    constants = output_constants(dxil, output / "disk-probe.dxil.txt")
    if constants != [15 / 16]:
        raise AssertionError(f"Expected the constant PCSS visibility 15/16, got output operands {constants}")

    shadow_mask = REPO / "shaders/pipelines/raster/deferred/lighting/shadows/ShadowMask.frag.hlsl"
    compile_pair(shadow_mask, output / "shadow-mask-dxil.dxil", output / "shadow-mask-vulkan.spv")
    print("PCSS regression passed: full blocker search still filters to visibility 15/16.")
    print("Compiled the probe and ShadowMask for DXIL/Vulkan; both SPIR-V modules validated.")


if __name__ == "__main__":
    main()
