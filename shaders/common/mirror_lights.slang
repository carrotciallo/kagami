// SPDX-License-Identifier: Apache-2.0
// Directional lights seen in flat mirrors (docs/rendering.md §4.7). The light that a chain of flat mirrors
// throws onto a surface arrives from one direction, like the light itself, so NEE can sample it:
// the way back over the mirrors is exact.

import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";

static const uint kNoMirrorLight = 0xFFFFFFFFu;

// The light as its image, without the outline of the mirrors.
LightRecord mirroredLight(FrameConstants* frame, MirrorLight m)
{
    LightRecord light = frame.lights[m.light];
    light.direction = m.direction;
    light.color *= m.reflectance;
    light.changed = m.changed;
    return light;
}

// Whether the ray from `p` along `l` meets every mirror on the way back to the light, each from its reflecting
// side. `distance` is that to the first of them (the last that the light meets), `total` that over all of
// them, or to the plane of the one it misses. `spread` widens the mirrors by an angle, radians.
bool reachesMirrorLight(FrameConstants* frame, MirrorLight m, float3 p, float3 l, float spread, out float distance,
                        out float total)
{
    distance = 0.0;
    total = 0.0;
    for (uint i = m.mirrorCount; i-- > 0;)
    {
        MirrorRecord mirror = frame.mirrors[m.mirrors[i]];
        float facing = dot(l, mirror.normal);
        float t = dot(mirror.center - p, mirror.normal) / min(facing, -1e-6);
        float3 q = p + l * t - mirror.center;
        distance = i + 1 == m.mirrorCount ? t : distance;
        total += t;
        float slack = spread * total;
        if (facing >= 0.0 || t < 1e-4 || abs(dot(q, mirror.axisU)) > 1.0 + slack * length(mirror.axisU) ||
            abs(dot(q, mirror.axisV)) > 1.0 + slack * length(mirror.axisV))
        {
            return false;
        }
        p += l * t;
        l = reflect(l, mirror.normal);
    }
    return true;
}

// The next part of the way back, from the mirror `m.mirrors[i]` that the ray from `origin` along `l` meets:
// moves `origin` onto the mirror, turns `l`, and returns the distance to the next mirror or 1e30 to the light.
float followMirrorLight(FrameConstants* frame, MirrorLight m, uint i, inout float3 origin, inout float3 l)
{
    MirrorRecord mirror = frame.mirrors[m.mirrors[i]];
    origin += l * (dot(mirror.center - origin, mirror.normal) / dot(l, mirror.normal));
    origin = offsetRayOrigin(origin, mirror.normal);
    l = reflect(l, mirror.normal);
    if (i == 0)
    {
        return 1e30;
    }
    MirrorRecord next = frame.mirrors[m.mirrors[i - 1]];
    return dot(next.center - origin, next.normal) / dot(l, next.normal) * 0.999;
}

// Whether a surface of `instance` with geometric normal `n` is the reflecting side of a mirror whose light NEE
// samples.
bool isMirrorSide(FrameConstants* frame, uint instance, float3 n)
{
    for (uint i = 0; i < frame.mirrorCount; ++i)
    {
        if (frame.mirrors[i].instance == instance && dot(frame.mirrors[i].normal, n) > 0.9999)
        {
            return true;
        }
    }
    return false;
}
