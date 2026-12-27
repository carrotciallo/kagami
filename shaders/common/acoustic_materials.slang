// SPDX-License-Identifier: Apache-2.0
// How materials absorb, pass and scatter sound (docs/audio.md §7), per band: below 800 Hz, to
// 8 kHz, above. Most absorptions and transmissions are the presets of Steam Audio's IPLMaterial;
// fabric, foliage and the scattering are estimates.

import "kagami/shader_lib/scene.slang";

struct AcousticMaterial
{
    float3 absorption;   // Share of the arriving energy that is not reflected.
    float3 transmission; // Amplitude that passes a wall, or one side of a sheet.
    float scattering;    // Share of the reflected energy that leaves diffusely.
};

// A switch and not a constant table: with an index into a table, NVIDIA's Windows driver 610.62 on an
// RTX 5060 returns the wrong row (#513). The renderer resolves kAcousticAuto before it stores a
// material.
AcousticMaterial acousticMaterial(MaterialRecord material)
{
    switch ((material.flags >> kMaterialAcousticShift) & kMaterialAcousticMask)
    {
    case kAcousticBrick:
        return { float3(0.03, 0.04, 0.07), float3(0.015, 0.015, 0.015), 0.3 };
    case kAcousticConcrete:
        return { float3(0.05, 0.07, 0.08), float3(0.015, 0.002, 0.001), 0.1 };
    case kAcousticWood:
        return { float3(0.11, 0.07, 0.06), float3(0.070, 0.014, 0.005), 0.2 };
    case kAcousticGlass:
        return { float3(0.06, 0.03, 0.02), float3(0.060, 0.044, 0.011), 0.05 };
    case kAcousticMetal:
        return { float3(0.20, 0.07, 0.06), float3(0.200, 0.025, 0.010), 0.1 };
    case kAcousticStone:
        return { float3(0.13, 0.20, 0.24), float3(0.015, 0.002, 0.001), 0.4 };
    case kAcousticCeramic:
        return { float3(0.01, 0.02, 0.02), float3(0.060, 0.044, 0.011), 0.1 };
    case kAcousticCarpet:
        return { float3(0.24, 0.69, 0.73), float3(0.020, 0.005, 0.003), 0.3 };
    case kAcousticFabric:
        return { float3(0.07, 0.40, 0.60), float3(0.900, 0.700, 0.500), 0.5 };
    case kAcousticGravel:
        return { float3(0.60, 0.70, 0.80), float3(0.031, 0.012, 0.008), 0.7 };
    case kAcousticFoliage:
        return { float3(0.10, 0.20, 0.40), float3(0.980, 0.950, 0.850), 0.9 };
    default: // kAcousticPlaster
        return { float3(0.12, 0.06, 0.04), float3(0.056, 0.056, 0.004), 0.1 };
    }
}
