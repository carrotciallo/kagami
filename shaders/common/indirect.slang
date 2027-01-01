// SPDX-License-Identifier: Apache-2.0
// Shared by the indirect-light passes (docs/rendering.md §5.2, §5.3): which lobes GI shades and how
// its rays are split between them.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/path.slang";
import "common/light_samples.slang";

// Cap on the radiance of a GI hit, per channel in nits: about 30 times a white surface in direct sun.
static const float kGiMaxRadiance = 1e6;

// Whether `r` has no specular lobe smooth enough for spec_trace, so the whole of its indirect
// specular is shaded from the GI sample (§5.3).
bool roughSpecular(DiReceiver r)
{
    bool smoothCoat = r.lobes.coat > 0.0 && r.lobes.coatRoughness < kSpecTraceMaxRoughness;
    return baseRoughness(r.lobes) >= kSpecTraceMaxRoughness && !smoothCoat;
}

// The lobes GI shades at `r`: the diffuse, the sheen and every specular lobe too rough for
// spec_trace (§5.3).
BsdfLobes indirectLobes(DiReceiver r)
{
    return routeSpecular(r.lobes, kSpecTraceMaxRoughness, 2.0, true);
}

// The share of gi_trace's initial samples drawn from the base GGX lobe of `gi`: its albedo against
// the diffuse and sheen lobes. Cosine directions rarely land in a glossy lobe.
float glossyShare(DiReceiver r, BsdfLobes gi)
{
    float nv = dot(r.material.normal, r.v);
    if (gi.baseSpecularOn <= 0.0 || nv <= kBsdfMinCos)
    {
        return 0.0;
    }
    float glossy = luminance(baseSpecularAlbedo(gi, nv));
    float rest = luminance(diffuseAlbedo(gi) + sheenAlbedo(gi, nv));
    return glossy > 0.0 ? glossy / (glossy + rest) : 0.0;
}
