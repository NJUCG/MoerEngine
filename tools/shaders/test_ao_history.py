"""Compile the production AO history predicates against disocclusion/footprint fixtures.

Runs without a GPU: DXC folds the actual shader helpers to eight expected pass
values. The Vulkan build is also validated, rather than testing a Python copy.
"""

if __package__:
    from .shader_probe import OUTPUT, PROBES, compile_shader, output_constants
else:
    from shader_probe import OUTPUT, PROBES, compile_shader, output_constants


def main() -> None:
    output = OUTPUT / "ao-history"
    probe = PROBES / "AoHistoryRegression.hlsl"
    dxil = output / "geometry-predicates.dxil"
    compile_shader(probe, dxil, "ps_6_8")
    compile_shader(probe, output / "geometry-predicates.spv", "ps_6_8")
    constants = output_constants(dxil, output / "geometry-predicates.dxil.txt")
    if constants != [1.0] * 8:
        raise AssertionError(f"AO geometry/footprint regression: {constants}")
    print("AO history passed: world-space identity, depth/normal disocclusion, invalid history, "
          "nearest-pixel footprint, layer separation and packed-normal validity.")


if __name__ == "__main__":
    main()
