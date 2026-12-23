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

static const AcousticMaterial kAcousticMaterials[13] = {
    { float3(0.12, 0.06, 0.04), float3(0.056, 0.056, 0.004), 0.1 },  // Auto; never stored.
    { float3(0.12, 0.06, 0.04), float3(0.056, 0.056, 0.004), 0.1 },  // Plaster
    { float3(0.03, 0.04, 0.07), float3(0.015, 0.015, 0.015), 0.3 },  // Brick
    { float3(0.05, 0.07, 0.08), float3(0.015, 0.002, 0.001), 0.1 },  // Concrete
    { float3(0.11, 0.07, 0.06), float3(0.070, 0.014, 0.005), 0.2 },  // Wood
    { float3(0.06, 0.03, 0.02), float3(0.060, 0.044, 0.011), 0.05 }, // Glass
    { float3(0.20, 0.07, 0.06), float3(0.200, 0.025, 0.010), 0.1 },  // Metal
    { float3(0.13, 0.20, 0.24), float3(0.015, 0.002, 0.001), 0.4 },  // Stone
    { float3(0.01, 0.02, 0.02), float3(0.060, 0.044, 0.011), 0.1 },  // Ceramic
    { float3(0.24, 0.69, 0.73), float3(0.020, 0.005, 0.003), 0.3 },  // Carpet
    { float3(0.07, 0.40, 0.60), float3(0.900, 0.700, 0.500), 0.5 },  // Fabric
    { float3(0.60, 0.70, 0.80), float3(0.031, 0.012, 0.008), 0.7 },  // Gravel
    { float3(0.10, 0.20, 0.40), float3(0.980, 0.950, 0.850), 0.9 },  // Foliage
};

AcousticMaterial acousticMaterial(MaterialRecord material)
{
    return kAcousticMaterials[(material.flags >> kMaterialAcousticShift) & kMaterialAcousticMask];
}
