// SPDX-License-Identifier: Apache-2.0
// The key light of toon surfaces (docs/rendering.md §4.6, RFC 0003 §3.2). ReSTIR DI leaves the key
// light out on them, and three passes add it back through the material's toon model:
// - toon_visibility: one shadow ray per toon pixel towards a point of the key light;
// - toon_temporal: accumulates that visibility over the frames;
// - toon_shade: filters what noise is left, evaluates the model and adds its radiance to the
//   emission signal, which every composition (denoised, ray-reconstructed, Mean) adds unchanged.
// Other pixels are untouched.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/denoise.slang";
import "common/fog.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/signals.slang";
import "common/toon.slang";
import "common/toon_edges.slang";
import "common/toon_through_hair.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<ToonParams> gToon;

static const float kNotToon = -1.0;
// Surfaces of its own instance that a shadow ray may pass (keyVisibility).
static const uint kMaxExits = 8;
static const float kMaxLength = 32.0;
static const float kChangeSigmas = 1.5;
static const float kRangeErrors = 5.0;
static const float kMaxMeanLength = 1024.0;

// Visibility of the key light along `ls` (fog excluded: toon_shade applies it to the irradiance).
// The model's ramp decides how a surface darkens where it turns away from the light, so a surface
// facing away does not count its own body as an occluder: the ray leaves the back of the pixel and
// passes the instance's back faces from inside. It otherwise cut the ramp at the geometric
// terminator, along the edges of the triangles. A front face of the instance (an arm over the
// torso) and every other instance still block it. With `ownShadowPainted` the front faces do not
// block it either: a face's SDF holds the shadows of its nose and brows.
float keyVisibility(FrameConstants* frame, GBufferPixel g, uint instance, LightSample ls, bool ownShadowPainted)
{
    float3 origin = offsetRayOrigin(g.position, g.geometricNormal);
    bool away = dot(ls.direction, g.geometricNormal) <= 0.0;
    if (away)
    {
        origin = offsetRayOrigin(gbufferBackPosition(g.position, g.geometricNormal, g.lodOffset), -g.geometricNormal);
    }
    float4 path = rayToEnd(origin, g.position, ls.direction, ls.distance);
    float3 direction = path.xyz;
    float distance = path.w;
    if (away || ownShadowPainted)
    {
        for (uint i = 0; i < kMaxExits; ++i)
        {
            RayDesc ray;
            ray.Origin = origin;
            ray.Direction = direction;
            ray.TMin = 0.0;
            ray.TMax = distance;
            TraceHit hit;
            if (!traceClosest(frame, ray, kTlasMaskOpaque, 0.0, hit) || hit.instance != instance)
            {
                break;
            }
            InstanceRecord record = frame.instances[instance];
            float2 b = hit.barycentrics;
            Surface s = interpolateSurface(frame, instance,
                                           primitiveIndices(frame.meshes[record.mesh], record.blasLod, hit.primitive),
                                           float3(1.0 - b.x - b.y, b.x, b.y), direction);
            if (s.frontFace && !ownShadowPainted)
            {
                return 0.0;
            }
            origin = offsetRayOrigin(s.position, -s.geometricNormal);
            distance -= hit.distance;
        }
    }
    float fog = fogTransmittance(frame, origin, direction, distance);
    float3 transmittance = shadowTransmittance(frame, origin, direction, distance);
    return fog > 0.0 ? saturate(luminance(transmittance) / fog) : 0.0;
}

// Weight of the painted shadow at `pixel` on a Face surface, 0 on the other models.
float paintedShadowWeight(FrameConstants* frame, uint2 vis, uint2 pixel)
{
    uint material = frame.instances[vis.x].material;
    ToonRecord t = frame.toonMaterials[material];
    if (t.model != kToonFace)
    {
        return 0.0;
    }
    return sampleTexture(t.faceTexture, frame.materials[material].sampler, visBufferSurface(frame, vis, pixel), 0.0).g;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void toonVisibilityMain(uint3 id : SV_DispatchThreadID)
{
    ToonParams p = gToon;
    FrameConstants* frame = p.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float visibility = kNotToon;
    uint2 vis = gStorageTexturesUint[p.gbuffer.visibility][id.xy].xy;
    if (vis.x != kInvalidInstance && toonShaded(frame, vis.x))
    {
        GBufferPixel g = loadGBuffer(frame, p.gbuffer, id.xy);
        Random random = Random(id.xy, frame.frameIndex, kRandomToonVisibility);
        LightSample ls = sampleLight(frame.lights[frame.toonKey], g.position, random.next2());
        float weight = paintedShadowWeight(frame, vis, id.xy);
        visibility = ls.valid ? keyVisibility(frame, g, vis.x, ls, random.next() < weight) : 0.0;
    }
    gStorageTextures[p.sample][id.xy] = float4(visibility, 0.0, 0.0, 0.0);
}

// Mean and count of this frame's samples on the same instance in the 5x5 neighborhood.
float2 neighborhood(ToonParams p, uint2 pixel, uint instance)
{
    float sum = 0.0;
    float count = 0.0;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            int2 q = int2(pixel) + int2(dx, dy);
            if (all(q >= 0) && all(q < int2(p.frame.extent)) &&
                gStorageTexturesUint[p.gbuffer.visibility][uint2(q)].x == instance)
            {
                sum += gStorageTextures[p.sample][uint2(q)].x;
                count += 1.0;
            }
        }
    }
    return float2(sum / count, count);
}

struct ToonHistory
{
    float value;
    float length; // 0: none.
    float2 box;   // Mean and mean binomial variance over the 5x5 pixels around the history.
};

float4 catmullRom(float f)
{
    return float4(((-0.5 * f + 1.0) * f - 0.5) * f, (1.5 * f - 2.5) * f * f + 1.0,
                  ((-1.5 * f + 2.0) * f + 0.5) * f, (0.5 * f - 0.5) * f * f);
}

// The history at `previous` (continuous pixel coordinates). Bilinear taps at a new subpixel offset
// every frame would blur a shadow edge by several pixels over the history's length, so a bicubic
// fetch takes over where the instance covers its whole footprint.
ToonHistory fetchHistory(ToonParams p, DnSurface current, float2 previous)
{
    ToonHistory h = ToonHistory(0.0, 0.0, float2(0.0));
    DnTaps taps = historyTaps(p.frame, p.surfaces, p.guide, current, previous);
    if (taps.count == 0)
    {
        return h;
    }
    h.value = fetchTaps(p.historyIn, taps).x;
    int2 base = int2(floor(previous - 0.5));
    float2 f = previous - 0.5 - float2(base);
    float4 cubicX = catmullRom(f.x);
    float4 cubicY = catmullRom(f.y);
    float cubic = 0.0;
    uint cubicTaps = 0;
    float3 box = float3(0.0);
    for (int dy = -2; dy <= 3; ++dy)
    {
        for (int dx = -2; dx <= 3; ++dx)
        {
            int2 q = base + int2(dx, dy);
            if (any(q < 0) || any(q >= int2(p.frame.prevInternalExtent)) ||
                gStorageTexturesUint[p.guide][uint2(q)].x != current.instance)
            {
                continue;
            }
            float2 tap = gStorageTextures[p.historyIn][uint2(q)].xy;
            if (tap.y <= 0.0)
            {
                continue;
            }
            float w = (dx == -2 ? 1.0 - f.x : dx == 3 ? f.x : 1.0) * (dy == -2 ? 1.0 - f.y : dy == 3 ? f.y : 1.0);
            box += w * float3(tap.x, tap.x * (1.0 - tap.x), 1.0);
            if (dx >= -1 && dx <= 2 && dy >= -1 && dy <= 2)
            {
                cubic += cubicX[dx + 1] * cubicY[dy + 1] * tap.x;
                ++cubicTaps;
            }
        }
    }
    if (taps.count == 4 && cubicTaps == 16)
    {
        h.value = saturate(cubic);
    }
    h.box = box.z > 0.0 ? box.xy / box.z : float2(h.value, h.value * (1.0 - h.value));
    // Where a tap is missing (the screen border, a disocclusion), the others stand in for it from
    // the side: a history that kept its length there would drag their shadow along.
    h.length = fetchTaps(p.historyIn, taps).y * taps.coverage;
    return h;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void toonTemporalMain(uint3 id : SV_DispatchThreadID)
{
    ToonParams p = gToon;
    FrameConstants* frame = p.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float x = gStorageTextures[p.sample][id.xy].x;
    if (x < 0.0)
    {
        gStorageTextures[p.historyOut][id.xy] = float4(0.0);
        gStorageTextures[p.filtered][id.xy] = float4(0.0, kNotToon, 0.0, 0.0);
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, kRandomToonTemporal);
    if (p.mean != 0)
    {
        float2 history = p.reset == 0 ? gStorageTextures[p.historyIn][id.xy].xy : float2(0.0);
        float length = min(history.y + 1.0, kMaxMeanLength);
        float mean = stochasticHalf(lerp(history.x, x, 1.0 / length), random.next());
        gStorageTextures[p.historyOut][id.xy] = float4(mean, length, 0.0, 0.0);
        gStorageTextures[p.filtered][id.xy] = float4(mean, 0.0, 0.0, 0.0);
        return;
    }
    DnSurface current = currentSurface(p.gbuffer, p.gbuffer.visibility, id.xy);
    ToonHistory history = ToonHistory(0.0, 0.0, float2(0.0));
    if (p.reset == 0)
    {
        float2 previous = previousUnjitteredPixel(frame, id.xy, gStorageTextures[p.motion][id.xy].xy);
        history = fetchHistory(p, current, previous);
    }
    float2 near = neighborhood(p, id.xy, current.instance);
    float length = min(history.length + 1.0, kMaxLength);
    float local = near.x;
    if (history.length > 0.0)
    {
        // A shadow that moves over the surface changes the mean of the neighborhood. Samples are
        // nearly binary: their mean strays from the history's by the binomial deviation, and what
        // exceeds that moves the history and shortens it. Comparing means of the same pixels
        // leaves a static penumbra alone, however steep.
        float deviation = sqrt(max(near.x * (1.0 - near.x), history.box.y) / near.y);
        float change = near.x - history.box.x;
        float excess = sign(change) * max(abs(change) - kChangeSigmas * deviation, 0.0);
        history.value = saturate(history.value + excess);
        local = saturate(history.box.x + excess);
        length = max(length / (1.0 + abs(excess) * length), 1.0);
    }
    float mean = lerp(history.value, x, 1.0 / length);
    // Standard error of the mean, from the visibility around the pixel: its own is 0 or 1 at the
    // ends of a penumbra however few shadow rays it has seen.
    float error = sqrt(local * (1.0 - local) / length);
    gStorageTextures[p.historyOut][id.xy] = float4(stochasticHalf(mean, random.next()), length, 0.0, 0.0);
    gStorageTextures[p.filtered][id.xy] = float4(mean, error, 0.0, 0.0);
}

// The accumulated visibility at `pixel`, blurred over a 7x7 neighborhood of the same surface as far
// as the standard errors allow. As in dn_atrous, range-rejected weight stays with the center.
float filterVisibility(ToonParams p, uint2 pixel)
{
    static const float kWeights[4] = { 1.0, 0.8007, 0.4111, 0.1353 }; // Gaussian, sigma 1.5.
    float2 center = gStorageTextures[p.filtered][pixel].xy;
    if (center.y == 0.0)
    {
        return center.x; // No shadow edge within the 5x5 pixels its error comes from.
    }
    DnSurface surface = currentGeometry(p.gbuffer, pixel);
    float invPlaneLimit = 1.0 / (kDnPlaneThreshold * footprintDistance(p.frame, surface.position));
    float sum = 0.0;
    float weights = 0.0;
    for (int dy = -3; dy <= 3; ++dy)
    {
        for (int dx = -3; dx <= 3; ++dx)
        {
            int2 q = int2(pixel) + int2(dx, dy);
            if (any(q < 0) || any(q >= int2(p.frame.extent)))
            {
                continue;
            }
            float2 tap = gStorageTextures[p.filtered][uint2(q)].xy;
            if (tap.y < 0.0)
            {
                continue;
            }
            DnSurface t = currentGeometry(p.gbuffer, uint2(q));
            float w = kWeights[abs(dx)] * kWeights[abs(dy)] * pow(saturate(dot(surface.normal, t.normal)), 16.0) *
                      exp(-abs(dot(surface.normal, t.position - surface.position)) * invPlaneLimit);
            sum += w * lerp(center.x, tap.x, exp(-abs(tap.x - center.x) / (kRangeErrors * max(center.y, tap.y))));
            weights += w;
        }
    }
    return sum / weights;
}

// Change of the shading normal along `axis` across `pixel`: the smaller difference to the two
// neighbors on the same instance, so that a silhouette or a crease does not widen the ramp.
float3 normalChange(ToonParams p, uint2 pixel, uint instance, int2 axis, float3 normal)
{
    float3 smallest = float3(0.0);
    float squared = 1e30;
    for (int side = -1; side <= 1; side += 2)
    {
        int2 q = int2(pixel) + side * axis;
        if (all(q >= 0) && all(q < int2(p.frame.extent)) &&
            gStorageTexturesUint[p.gbuffer.visibility][uint2(q)].x == instance)
        {
            float3 change = gStorageTextures[p.gbuffer.normal][uint2(q)].xyz - normal;
            if (dot(change, change) < squared)
            {
                smallest = change;
                squared = dot(change, change);
            }
        }
    }
    return smallest;
}

FaceInputs faceInputs(FrameConstants* frame, ToonRecord t, uint sampler, Surface s, ToonFrame axes, float3 l)
{
    FaceInputs face;
    face.weight = sampleTexture(t.faceTexture, sampler, s, 0.0).g;
    if (dot(l, axes.left) < 0.0)
    {
        s.uv.x = 1.0 - s.uv.x;
        s.uvDdx.x = -s.uvDdx.x;
        s.uvDdy.x = -s.uvDdy.x;
    }
    face.sdf = sampleTexture(t.faceTexture, sampler, s, 0.0).r;
    float2 uv = s.uv;
    s.uv = uv + s.uvDdx;
    float dx = sampleTexture(t.faceTexture, sampler, s, 0.0).r - face.sdf;
    s.uv = uv + s.uvDdy;
    float dy = sampleTexture(t.faceTexture, sampler, s, 0.0).r - face.sdf;
    face.footprint = length(float2(dx, dy));
    return face;
}

// Largest squared roughness that the pixel's footprint adds: a crease must not turn into a blur.
static const float kMaxFootprintAlpha2 = 0.18;

// The specular response of the material to the key light: the BSDF's, for every lobe that is not a
// mirror (spec_trace shows the light in those). It is evaluated towards the light's center only, so
// the lobes are widened by the disk that the light covers and by the change of the normal across the
// pixel. Both are variances of the half vector, and alpha^2 is twice the variance per axis: a disk
// of angular radius r has r^2 / 16, as the half vector turns by half the light's angle; a Gaussian
// pixel has |change|^2 / (2 pi) (Tokuyoshi and Kaplanyan 2019).
float3 keySpecular(FrameConstants* frame, ToonRecord t, ToonInputs i, MaterialSample m, float lightRadius)
{
    if (t.model == kToonHair || t.specularStrength == 0.0 ||
        dot(i.normal, i.l) <= kBsdfMinCos || dot(m.normal, i.v) <= kBsdfMinCos)
    {
        return float3(0.0);
    }
    BsdfLobes b = routeSpecular(decompose(frame.bsdfLuts, m, i.v, false), kMirrorRoughness, 2.0, true);
    float turn = dot(i.normalDdx, i.normalDdx) + dot(i.normalDdy, i.normalDdy);
    float widening = lightRadius * lightRadius / 8.0 + min(turn / kPi, kMaxFootprintAlpha2);
    b.alpha = min(sqrt(b.alpha * b.alpha + widening), 1.0);
    b.alphaT = min(sqrt(b.alphaT * b.alphaT + widening), 1.0);
    b.alphaB = min(sqrt(b.alphaB * b.alphaB + widening), 1.0);
    b.coatAlpha = min(sqrt(b.coatAlpha * b.coatAlpha + widening), 1.0);
    if (t.specularToony > 0.0)
    {
        // A ramp over the distribution of the base lobe relative to its peak, which keeps the height
        // of the peak and turns its slope into an edge at half that height.
        float3 h = normalize(i.v + i.l);
        float peak = 1.0 / (kPi * b.alphaT * b.alphaB);
        float x = baseD(b, i.normal, h) / peak;
        float2 change = float2(baseD(b, normalize(i.normal + i.normalDdx), h),
                             baseD(b, normalize(i.normal + i.normalDdy), h)) / peak - x;
        float edge = 0.5 * t.specularToony;
        b.baseSpecularOn *= filteredRamp(x, edge, 1.0 - edge, length(change)) / max(x, 1e-6);
    }
    return evaluateLobes(b, m.normal, i.v, i.l).specular *
           (t.specularStrength * min(i.shadowMask, i.visibility));
}

float3 shadeToon(FrameConstants* frame, ToonRecord t, ToonInputs i, Surface s, ToonFrame axes)
{
    uint sampler = frame.materials[s.material].sampler;
    switch (t.model)
    {
    case kToonFace:
        return shadeFace(t, i, axes, faceInputs(frame, t, sampler, s, axes, i.l));
    case kToonHair:
    {
        // Hair is unwrapped with its strands along the texture's vertical axis.
        float3 tangent;
        float3 strand;
        if (!surfaceTangent(s, i.normal, tangent, strand))
        {
            return shadeGeneric(t, i);
        }
        float shift = 0.0;
        if (t.highlightShiftTexture != 0)
        {
            shift = (sampleTexture(t.highlightShiftTexture, sampler, s, 0.0).r - 0.5) * t.highlightShiftTextureScale;
        }
        return shadeHair(t, i, axes, strand, shift);
    }
    default: // kToonGeneric
        return shadeGeneric(t, i);
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void toonShadeMain(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    ToonParams p = gToon;
    FrameConstants* frame = p.frame;
    bool toon = all(id.xy < frame.extent) && gStorageTextures[p.filtered][id.xy].y >= 0.0;
    uint2 vis = uint2(0);
    Surface s = {};
    float outlineWidth = 0.0;
    if (toon)
    {
        vis = gStorageTexturesUint[p.gbuffer.visibility][id.xy].xy;
        s = visBufferSurface(frame, vis, id.xy);
        outlineWidth = linesToPixels(frame, frame.toonMaterials[s.material].outlineWidth);
    }
    loadOutlineWindow(frame, p.gbuffer.position, group.xy, index, outlineWidth);
    if (!toon)
    {
        return;
    }
    GBufferPixel g = loadGBuffer(frame, p.gbuffer, id.xy);
    ToonRecord t = frame.toonMaterials[s.material];
    uint sampler = frame.materials[s.material].sampler;
    ToonKey key = toonKeyAt(frame.lights[frame.toonKey], g.position);

    ToonInputs i;
    float diffuse = 1.0 - g.material.metallic;
    i.baseColor = g.material.baseColor * diffuse;
    i.shadeColor = toonShadeColor(t, sampler, s) * diffuse;
    float3 albedo = gStorageTextures[p.diffuseAlbedo][id.xy].rgb;
    if (t.model == kToonHair)
    {
        float3 back = gbufferBackPosition(g.position, g.geometricNormal, g.lodOffset);
        HairPigment pigment = pigmentBehindHair(frame, offsetRayOrigin(back, -g.geometricNormal), -g.v);
        i.baseColor = lerp(i.baseColor, pigment.baseColor, pigment.amount);
        i.shadeColor = lerp(i.shadeColor, pigment.shadeColor, pigment.amount);
        albedo = lerp(albedo, pigment.baseColor, pigment.amount);
        t.primaryColor *= 1.0 - pigment.amount;
        t.secondaryColor *= 1.0 - pigment.amount;
    }
    float3 rim = t.rimColor;
    if (t.rimMultiplyTexture != 0)
    {
        rim *= sampleTexture(t.rimMultiplyTexture, sampler, s, 0.0).rgb;
    }
    i.rimColor = max(rec709ToRec2020(rim), float3(0.0));
    i.shadingShift = t.shadingShift;
    if (t.shadingShiftTexture != 0)
    {
        i.shadingShift += sampleTexture(t.shadingShiftTexture, sampler, s, 0.0).r * t.shadingShiftTextureScale;
    }
    i.shadowMask = t.shadowMaskTexture != 0 ? sampleTexture(t.shadowMaskTexture, sampler, s, 0.0).r : 1.0;
    i.normal = g.material.normal;
    i.v = g.v;
    i.l = key.direction;
    i.visibility = lerp(1.0, filterVisibility(p, id.xy), t.shadowStrength);
    i.normalDdx = normalChange(p, id.xy, vis.x, int2(1, 0), i.normal);
    i.normalDdy = normalChange(p, id.xy, vis.x, int2(0, 1), i.normal);

    i.specular = keySpecular(frame, t, i, g.material, key.angularRadius);

    float3 irradiance = key.irradiance * fogTransmittance(frame, g.position, key.direction, key.distance);
    ToonFrame axes = toonFrame(frame, frame.instances[vis.x]);
    // An outline is drawn over the rim and darkens all other light of the surface, and only that: the
    // fog and what blends over the surface come later.
    float line = outlineCoverage(frame, id.xy, outlineWidth);
    float3 outline = lerp(float3(1.0), max(rec709ToRec2020(t.outlineColor), float3(0.0)), line);
    float depthRim = depthRimCoverage(frame, p.gbuffer.position, id.xy, t.depthRimWidth, i.v, i.l) * (1.0 - line);
    float3 reflected = shadeToon(frame, t, i, s, axes) +
                       max(rec709ToRec2020(t.depthRimColor), float3(0.0)) *
                           (depthRim * min(i.shadowMask, i.visibility) / kPi);
    float3 radiance = reflected * irradiance * frame.exposure;
    gStorageTextures[p.diffuseAlbedo][id.xy].rgb = albedo * outline;
    gStorageTextures[p.specularAlbedo][id.xy].rgb *= outline;
    float4 emission = gStorageTextures[p.emission][id.xy];
    gStorageTextures[p.emission][id.xy] =
        float4(min((emission.rgb + radiance) * outline, float3(kMaxSignal)), emission.a);
}
