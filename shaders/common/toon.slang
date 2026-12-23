// SPDX-License-Identifier: Apache-2.0
// Stylized shading models (docs/rfc/0003-stylized-lighting.md §3.2, §3.3). A model turns the
// analytic key light and its denoised, ray-traced visibility into the light a toon surface sends to
// the camera; all other light on the surface stays physical (docs/rendering.md §4.6).

import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/sampling.slang";

// Whether `instance` is shaded by its toon model: the frame needs a key light for that.
bool toonShaded(FrameConstants* frame, uint instance)
{
    return frame.toonKey != kNoToonKey &&
           (frame.materials[frame.instances[instance].material].flags & kMaterialToon) != 0;
}

// The key light as its analytic center sees `p`: an area light spreads only its shadow.
struct ToonKey
{
    float3 direction;  // Unit, towards the light.
    float distance;
    float angularRadius;
    float3 irradiance; // At normal incidence, unshadowed.
};

ToonKey toonKeyAt(LightRecord light, float3 p)
{
    ToonKey k;
    if (light.type == kLightDirectional)
    {
        k.direction = -light.direction;
        k.distance = 1e30;
        k.angularRadius = light.radius;
        k.irradiance = light.color * light.intensity;
        return k;
    }
    float3 toLight = light.position - p;
    float d2 = max(dot(toLight, toLight), 1e-12);
    k.distance = sqrt(d2);
    k.direction = toLight / k.distance;
    k.angularRadius = min(light.radius / k.distance, 1.0);
    k.irradiance = light.color * spotEmission(light, -k.direction) * (light.intensity / d2);
    return k;
}

// Integral of saturate((x - lo) / (hi - lo)) from -infinity to `x`.
float rampIntegral(float x, float lo, float hi)
{
    if (x <= lo)
    {
        return 0.0;
    }
    return x >= hi ? x - 0.5 * (lo + hi) : (x - lo) * (x - lo) / (2.0 * (hi - lo));
}

// The ramp from 0 at `lo` to 1 at `hi`, averaged over a pixel that spans `footprint` around `x`: a
// hard edge stays one pixel wide at any distance.
float filteredRamp(float x, float lo, float hi, float footprint)
{
    if (footprint < 1e-3)
    {
        return hi > lo ? saturate((x - lo) / (hi - lo)) : (x >= lo ? 1.0 : 0.0);
    }
    return saturate((rampIntegral(x + 0.5 * footprint, lo, hi) - rampIntegral(x - 0.5 * footprint, lo, hi)) / footprint);
}

static const float kMinHorizontal = 0.25;

// Axes of a character, which the Face and Hair models shade in: glTF's, so a face looks along +Z of
// its model with +X to its own left. The head joint of a skinned instance turns them.
struct ToonFrame
{
    float3 left; // Unit, as the others.
    float3 up;
    float3 forward;
};

ToonFrame toonFrame(FrameConstants* frame, InstanceRecord instance)
{
    MeshRecord mesh = frame.meshes[instance.mesh];
    ToonFrame f;
    f.left = normalize(transformDirection(instance.objectToWorld, cross(mesh.headUp, mesh.headForward)));
    f.up = normalize(transformDirection(instance.objectToWorld, mesh.headUp));
    f.forward = normalize(transformDirection(instance.objectToWorld, mesh.headForward));
    return f;
}

// `v` without its part along the character's up axis: of unit length, but fading to zero for a `v`
// within about 15 degrees of that axis, where the horizontal direction loses its meaning.
float3 horizontalDirection(ToonFrame frame, float3 v)
{
    float3 h = v - frame.up * dot(v, frame.up);
    return h / max(length(h), kMinHorizontal);
}

struct ToonInputs
{
    float3 baseColor;  // Linear Rec.2020, as every color here; metals have no diffuse color.
    float3 shadeColor;
    float3 rimColor;
    float shadingShift; // With its texture applied.
    float shadowMask;   // 1 where no shadow is painted.
    float3 normal;
    float3 v;           // Unit, towards the camera.
    float3 l;           // Unit, towards the key light.
    float visibility;   // Denoised, [0, 1], with the shadow strength applied.
    float3 normalDdx;   // Change of the normal across the pixel.
    float3 normalDdy;
    float3 specular;    // Specular term, with its shadows; Hair has highlights of its own instead.
};

// Share of the base color in the diffuse term: a ramp over `x`, N·L or what stands in for it, that
// is averaged over the change of `x` across the pixel and limited by the shadows.
float litFactor(ToonRecord t, ToonInputs i, float x, float footprint)
{
    float ramp = filteredRamp(x + i.shadingShift, t.shadingToony - 1.0, 1.0 - t.shadingToony, footprint);
    return min(min(i.shadowMask, ramp), i.visibility);
}

float normalFootprint(ToonInputs i)
{
    return length(float2(dot(i.normalDdx, i.l), dot(i.normalDdy, i.l)));
}

// The diffuse term and the parametric rim, which every model shares. Like the specular term and the
// models below, the result is radiance per unit of key irradiance.
float3 shadeLit(ToonRecord t, ToonInputs i, float lit)
{
    float fresnel = pow(saturate(1.0 - dot(i.normal, i.v) + t.rimLift), max(t.rimFresnelPower, 1e-5));
    float3 rim = i.rimColor * (fresnel * lerp(1.0, lit, t.rimLightingMix));
    return (lerp(i.shadeColor, i.baseColor, lit) + rim) / kPi;
}

// The MToon 1.0 import target.
float3 shadeGeneric(ToonRecord t, ToonInputs i)
{
    return shadeLit(t, i, litFactor(t, i, dot(i.normal, i.l), normalFootprint(i))) + i.specular;
}

struct FaceInputs
{
    float sdf;       // On the light's side of the face.
    float footprint; // Change of the SDF across the pixel.
    float weight;    // 1: the SDF alone, 0: N·L alone.
};

// Generic with a painted threshold in place of N·L: a texel is lit while the light, seen from
// above, is within acos(1 - 2 sdf) of the face's forward axis.
float3 shadeFace(ToonRecord t, ToonInputs i, ToonFrame frame, FaceInputs face)
{
    float3 light = horizontalDirection(frame, i.l);
    float weight = face.weight * length(light);
    float x = lerp(dot(i.normal, i.l), 2.0 * face.sdf - 1.0 + dot(light, frame.forward), weight);
    return shadeLit(t, i, litFactor(t, i, x, lerp(normalFootprint(i), 2.0 * face.footprint, weight))) + i.specular;
}

// A Kajiya-Kay highlight around the plane normal to the strand, `strand` tilted by `shift` towards
// the normal. Its variance 1 / exponent grows by that of the pixel's footprint at constant energy.
float hairHighlight(ToonInputs i, float3 strand, float3 h, float shift, float exponent)
{
    float3 s = normalize(strand + i.normal * shift);
    float x = dot(s, h);
    // The strand turns with the normal.
    float along = dot(i.normal, s);
    float across = dot(i.normal, h);
    float2 change = float2(dot(i.normalDdx, h) * along - dot(i.normalDdx, s) * across,
                           dot(i.normalDdy, h) * along - dot(i.normalDdy, s) * across);
    float widening = 1.0 / (1.0 + exponent * dot(change, change) / 12.0);
    return sqrt(widening) * pow(saturate(1.0 - x * x), 0.5 * exponent * widening);
}

// Generic with two highlights where the light is. The height of the camera does not move them: they
// see it at the height of the surface.
float3 shadeHair(ToonRecord t, ToonInputs i, ToonFrame frame, float3 strand, float shift)
{
    float lit = litFactor(t, i, dot(i.normal, i.l), normalFootprint(i));
    float3 h = i.l + horizontalDirection(frame, i.v);
    h /= max(length(h), 1e-4);
    float3 highlights =
        max(rec709ToRec2020(t.primaryColor), float3(0.0)) *
            hairHighlight(i, strand, h, t.primaryShift + shift, t.primaryExponent) +
        max(rec709ToRec2020(t.secondaryColor), float3(0.0)) *
            hairHighlight(i, strand, h, t.secondaryShift + shift, t.secondaryExponent);
    return shadeLit(t, i, lit) + highlights * (lit / kPi);
}
