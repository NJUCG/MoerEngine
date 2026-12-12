"""Compile constant checks of the production AO hemisphere sampling helper.

The probe covers six axis normals and two oblique normals, with samples at the
pole, horizon and intermediate elevations. Requires DXC and spirv-val.
"""

if __package__:
    from .shader_probe import OUTPUT, PROBES, compile_pair, output_constants
else:
    from shader_probe import OUTPUT, PROBES, compile_pair, output_constants


def main() -> None:
    output = OUTPUT / "ao-geometry"
    dxil = output / "hemisphere.dxil"
    compile_pair(PROBES / "AoGeometryRegression.hlsl", dxil, output / "hemisphere.spv")
    constants = output_constants(dxil, output / "hemisphere.dxil.txt")
    if constants != [0.0, 0.0, 0.0, 56.0]:
        raise AssertionError(f"AO hemisphere projection, unit-length or outward-direction failure: {constants}")
    print("AO hemisphere regression passed: 56 cases preserve cosine projection, unit length and outward direction.")
    print("DXIL/Vulkan compilation passed; SPIR-V validation passed.")


if __name__ == "__main__":
    main()
