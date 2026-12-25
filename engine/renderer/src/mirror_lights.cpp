// SPDX-License-Identifier: Apache-2.0
// The light of the directional lights that flat mirrors throw onto other surfaces
// (docs/rendering.md §4.7): one gpu::MirrorLight for each way over up to kMaxMirrorBounces mirrors
// that some light takes.

#include "renderer_impl.hpp"

#include <kagami/core/color.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <vector>

namespace kagami::renderer {
namespace {

static_assert(sizeof(gpu::MirrorLight::mirrors) == gpu::kMaxMirrorBounces * sizeof(std::uint32_t));

constexpr float kMirrorRoughness = 0.035F; ///< common/bsdf_lobes.slang.

[[nodiscard]] Vec3 vec3(const gpu::Float3& v) {
    return {v.x, v.y, v.z};
}
[[nodiscard]] gpu::Float3 float3(const Vec3& v) {
    return {v.x, v.y, v.z};
}
[[nodiscard]] Vec3 reflect(const Vec3& d, const Vec3& n) {
    return d - (2.0F * dot(d, n) * n);
}
[[nodiscard]] bool samePlacement(const Placement& a, const Placement& b) {
    return a.position == b.position && a.rotation == b.rotation && a.scale == b.scale;
}

/// A convex polygon. A rectangle cut by the five planes of throwOnto() for each further mirror has
/// at most 4 + 5 * (kMaxMirrorBounces - 1) corners.
struct Polygon {
    std::array<Vec3, 4 + (5 * (gpu::kMaxMirrorBounces - 1))> corners;
    std::size_t count = 0;

    void add(const Vec3& corner) { corners.at(count++) = corner; }
};

struct Mirror {
    gpu::MirrorRecord record{};
    Polygon outline; ///< Camera-relative.
    Vec3 f0;         ///< Linear Rec.2020.
    bool moved = false;
};

/// The part of the convex `polygon` where dot(p, normal) >= offset.
[[nodiscard]] Polygon clip(const Polygon& polygon, const Vec3& normal, float offset) {
    Polygon out;
    for (std::size_t i = 0; i < polygon.count; ++i) {
        const Vec3& a = polygon.corners.at(i);
        const Vec3& b = polygon.corners.at((i + 1) % polygon.count);
        const float da = dot(a, normal) - offset;
        const float db = dot(b, normal) - offset;
        if (da >= 0.0F) {
            out.add(a);
        }
        if ((da >= 0.0F) != (db >= 0.0F)) {
            out.add(a + ((b - a) * (da / (da - db))));
        }
    }
    return out;
}

/// The part of `mirror` that light along `direction` from `lit`, a part of another mirror, reaches.
/// `spread` is the angular radius of the light.
[[nodiscard]] Polygon throwOnto(const Mirror& mirror, const Polygon& lit, const Vec3& direction,
                                float spread) {
    const Vec3 center = vec3(mirror.record.center);
    const Vec3 normal = vec3(mirror.record.normal);
    // In front of the mirror, then along the light into its plane.
    Polygon part = clip(lit, normal, dot(center, normal) + 1e-4F);
    float reach = 0.0F;
    for (Vec3& p : std::span(part.corners).first(part.count)) {
        const float t = dot(center - p, normal) / dot(direction, normal);
        p += direction * t;
        reach = std::max(reach, t);
    }
    for (const gpu::Float3& axis : {mirror.record.axisU, mirror.record.axisV}) {
        const Vec3 a = vec3(axis);
        const float half = 1.0F + (spread * reach * length(a));
        part = clip(clip(part, a, dot(center, a) - half), -a, -dot(center, a) - half);
    }
    return part;
}

/// Reflectance of a smooth metal (Schlick, as common/bsdf.slang).
[[nodiscard]] Vec3 reflectance(const Vec3& f0, float cosine) {
    const float grazing = std::pow(1.0F - cosine, 5.0F);
    return f0 + ((Vec3{1.0F, 1.0F, 1.0F} - f0) * grazing);
}

/// A way of some light over mirrors, with the part of the last one that it lights.
struct Way {
    gpu::MirrorLight light{};
    Polygon lit;
};

/// `way` with one more bounce, from mirrors[i]; a light with a direction and no mirrors begins one.
[[nodiscard]] Way over(const Way& way, std::span<const Mirror> mirrors, std::uint32_t i,
                       float cosine, const Polygon& lit) {
    const Mirror& mirror = mirrors[i];
    const Vec3 r = reflectance(mirror.f0, cosine);
    Way next{.light = way.light, .lit = lit};
    next.light.direction =
        float3(normalize(reflect(vec3(way.light.direction), vec3(mirror.record.normal))));
    next.light.reflectance = {way.light.reflectance.x * r.x, way.light.reflectance.y * r.y,
                              way.light.reflectance.z * r.z};
    next.light.mirrors.at(next.light.mirrorCount++) = i;
    next.light.changed |= mirror.moved ? 1U : 0U;
    return next;
}

/// The ways of the directional lights over the mirrors, the short ones first: they carry more light
/// when there are more than kMaxMirrorLights.
void findWays(std::span<const gpu::LightRecord> lights, std::span<const Mirror> mirrors,
              std::vector<gpu::MirrorLight>& out) {
    std::array<Way, gpu::kMaxMirrorLights> ways;
    std::size_t count = 0;
    const auto extend = [&](const Way& way, float spread) {
        for (std::uint32_t i = 0; i < mirrors.size() && count < ways.size(); ++i) {
            const Vec3 direction = vec3(way.light.direction);
            const float cosine = -dot(direction, vec3(mirrors[i].record.normal));
            if (cosine <= 1e-3F) {
                continue; // The mirror that the light comes from, too.
            }
            const Polygon lit = way.light.mirrorCount == 0
                                    ? mirrors[i].outline
                                    : throwOnto(mirrors[i], way.lit, direction, spread);
            if (lit.count >= 3) {
                ways.at(count++) = over(way, mirrors, i, cosine, lit);
            }
        }
    };
    for (std::uint32_t l = 0; l < lights.size(); ++l) {
        const gpu::LightRecord& light = lights[l];
        if (light.type != static_cast<std::uint32_t>(gpu::LightType::Directional)) {
            break;
        }
        extend({.light = {.direction = light.direction,
                          .light = l,
                          .reflectance = {1.0F, 1.0F, 1.0F},
                          .changed = light.changed},
                .lit = {}},
               light.radius);
    }
    for (std::size_t w = 0; w < count; ++w) {
        if (ways.at(w).light.mirrorCount < gpu::kMaxMirrorBounces) {
            extend(Way(ways.at(w)), lights[ways.at(w).light.light].radius);
        }
    }
    for (const Way& way : std::span(ways).first(count)) {
        out.push_back(way.light);
    }
}

/// `desc` on `instance`, whose material has the linear Rec.709 color `color`; nullopt when it is no
/// rectangle.
[[nodiscard]] std::optional<Mirror> placeMirror(const MirrorDesc& desc,
                                                const InstanceDesc& instance,
                                                const gpu::Float4& color, const Vec3d& origin) {
    const Placement& at = instance.current;
    const auto turned = [&](const Vec3& v) {
        return rotate(at.rotation, {v.x * at.scale.x, v.y * at.scale.y, v.z * at.scale.z});
    };
    const Vec3 center = toCameraRelative(at.position, origin) + turned(desc.center);
    const Vec3 u = turned(desc.halfU);
    const Vec3 v = turned(desc.halfV);
    const float areaU = dot(u, u);
    const float areaV = dot(v, v);
    // Written so NaN fails every test.
    const bool rectangle =
        areaU > 0.0F && areaV > 0.0F && std::abs(dot(u, v)) <= 1e-3F * std::sqrt(areaU * areaV);
    if (!rectangle) {
        return std::nullopt;
    }
    const Vec3d f0 = color::kRec709ToRec2020 * Vec3d{color.x, color.y, color.z};
    return Mirror{
        .record = {.center = float3(center),
                   .instance = desc.instance,
                   .normal = float3(normalize(cross(u, v))),
                   .axisU = float3(u * (1.0F / areaU)),
                   .axisV = float3(v * (1.0F / areaV))},
        .outline = {.corners = {center - u - v, center + u - v, center + u + v, center - u + v},
                    .count = 4},
        .f0 = {static_cast<float>(f0.x), static_cast<float>(f0.y), static_cast<float>(f0.z)},
        .moved = !samePlacement(at, instance.previous)};
}

} // namespace

bool Renderer::Impl::isMirror(MaterialId id) const {
    const MaterialGpu* material = materials.get(id);
    return material != nullptr && material->record.metallic == 1.0F &&
           material->record.roughness < kMirrorRoughness &&
           material->record.baseColorTexture == 0 && material->record.metalRoughTexture == 0 &&
           (material->record.flags & (gpu::kMaterialAlphaModeMask | gpu::kMaterialExtension)) == 0U;
}

Result<void> Renderer::Impl::gatherMirrors(const FrameDesc& frame, const Vec3d& origin,
                                           std::span<const gpu::LightRecord> lights,
                                           gpu::FrameConstants& constants) {
    scratchMirrors.clear();
    scratchMirrorLights.clear();
    if (frame.mirrors.size() > gpu::kMaxMirrors) {
        return makeError(ErrorCode::InvalidArgument, "more than kMaxMirrors mirrors");
    }
    std::array<Mirror, gpu::kMaxMirrors> mirrorsOfFrame;
    for (const MirrorDesc& desc : frame.mirrors) {
        const InstanceDesc* instance =
            desc.instance < frame.instances.size() ? &frame.instances[desc.instance] : nullptr;
        if (instance == nullptr || !isMirror(instance->material)) {
            return makeError(ErrorCode::InvalidArgument,
                             "a mirror needs an instance with an opaque, smooth, untextured metal");
        }
        const std::optional<Mirror> mirror = placeMirror(
            desc, *instance, materials.get(instance->material)->record.baseColorFactor, origin);
        if (!mirror) {
            return makeError(ErrorCode::InvalidArgument, "a mirror needs a rectangle");
        }
        mirrorsOfFrame.at(scratchMirrors.size()) = *mirror;
        scratchMirrors.push_back(mirror->record);
    }
    const std::span<const Mirror> mirrors = std::span(mirrorsOfFrame).first(scratchMirrors.size());
    findWays(lights, mirrors, scratchMirrorLights);
    constants.mirrorCount = static_cast<std::uint32_t>(scratchMirrors.size());
    constants.mirrorLightCount = static_cast<std::uint32_t>(scratchMirrorLights.size());

    // Where the light was, for the denoiser: behind the arrays of this frame while it moves.
    std::vector<gpu::MirrorRecord>& former = mirrorHistory.mirrors;
    std::vector<gpu::MirrorLight>& formerLights = mirrorHistory.lights;
    const auto changed = [](const auto& entry) { return entry.changed != 0; };
    const bool moves = former.size() != mirrors.size() ||
                       std::ranges::any_of(mirrors, [](const Mirror& m) { return m.moved; }) ||
                       std::ranges::any_of(lights, changed);
    if (moves) {
        const Vec3 shift = toCameraRelative(mirrorHistory.origin, origin);
        for (gpu::MirrorRecord& mirror : former) {
            mirror.center = float3(vec3(mirror.center) + shift);
        }
        for (gpu::MirrorLight& light : formerLights) {
            for (std::uint32_t& mirror : std::span(light.mirrors).first(light.mirrorCount)) {
                mirror += constants.mirrorCount;
            }
        }
        scratchMirrors.insert(scratchMirrors.end(), former.begin(), former.end());
        scratchMirrorLights.insert(scratchMirrorLights.end(), formerLights.begin(),
                                   formerLights.end());
        constants.formerMirrorLightCount = static_cast<std::uint32_t>(formerLights.size());
    }
    former.assign(scratchMirrors.begin(), scratchMirrors.begin() + constants.mirrorCount);
    formerLights.assign(scratchMirrorLights.begin(),
                        scratchMirrorLights.begin() + constants.mirrorLightCount);
    mirrorHistory.origin = origin;
    return {};
}

} // namespace kagami::renderer
