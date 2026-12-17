"""Check constant lighting fixtures using the production HLSL functions."""

if __package__:
    from .shader_probe import OUTPUT, PROBES, compile_pair, output_constants
else:
    from shader_probe import OUTPUT, PROBES, compile_pair, output_constants


def main() -> None:
    output = OUTPUT / "deferred-lighting"
    dxil = output / "lighting.dxil"
    compile_pair(PROBES / "DeferredLightingRegression.hlsl", dxil, output / "lighting.spv")
    values = output_constants(dxil, output / "lighting.dxil.txt")
    if values != [1.0] * 24:
        raise AssertionError(f"Deferred material, direct lighting or visibility regression: {values}")
    print("Deferred lighting passed: glTF channels, Fresnel, diffuse, GGX, shadow ownership, "
          "environment mapping, tangent frames and HDR emission.")


if __name__ == "__main__":
    main()
