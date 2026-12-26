// SPDX-License-Identifier: Apache-2.0
#include "cook_procmesh.hpp"

#include "cook_acoustic.hpp"
#include "json_members.hpp"
#include "terrain_mesh.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

/// `members` read every parameter of `mesh`; fails with the first parameter error.
[[nodiscard]] Result<runtime::MeshBuffers> checked(const Members& members,
                                                   runtime::MeshBuffers mesh) {
    if (auto valid = members.result(); !valid) {
        return std::unexpected(valid.error());
    }
    return mesh;
}

[[nodiscard]] bool finiteVec3(const Vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

[[nodiscard]] bool unit(float v) {
    return v >= 0.0F && v <= 1.0F;
}

[[nodiscard]] bool unitColor(const Vec3& c) {
    return unit(c.x) && unit(c.y) && unit(c.z);
}

[[nodiscard]] Result<runtime::MeshBuffers> denseMesh(const yyjson_val* recipe,
                                                     std::string_view shape) {
    constexpr std::array kShapes{
        std::pair{"rock", TerrainShape::Rock},
        std::pair{"column", TerrainShape::Column},
        std::pair{"arch", TerrainShape::Arch},
        std::pair{"terrain", TerrainShape::Terrain},
    };
    for (const auto& [name, kind] : kShapes) {
        if (shape != name) {
            continue;
        }
        const bool isRock = kind == TerrainShape::Rock;
        Members m(recipe, std::string(shape), {"shape", "material", "density", "seed"});
        const float density = m.number("density", isRock ? 4.0F : 32.0F);
        const float seed = m.number("seed", 1.0F);
        if (auto valid = m.result(); !valid) {
            return std::unexpected(valid.error());
        }
        if (!std::isfinite(density) || !std::isfinite(seed) || density < (isRock ? 0.0F : 4.0F) ||
            density > (isRock ? 7.0F : 547.0F) || std::trunc(density) != density || seed < 0.0F ||
            seed > 16777215.0F || std::trunc(seed) != seed) {
            return makeError(ErrorCode::InvalidArgument, "invalid procedural mesh density or seed");
        }
        return makeTerrainMesh(kind, static_cast<std::uint32_t>(density),
                               static_cast<std::uint32_t>(seed));
    }
    return makeError(ErrorCode::InvalidArgument,
                     std::format("unknown procedural shape '{}'", shape));
}

[[nodiscard]] Result<runtime::MeshBuffers> roomMesh(const yyjson_val* recipe) {
    Members m(recipe, "room",
              {"shape", "material", "interior", "wallThickness", "windowSize", "windowSill"});
    const runtime::RoomDesc defaults{};
    const auto window = m.numbers<2>("windowSize", {defaults.windowSize.x, defaults.windowSize.y});
    const runtime::RoomDesc desc{.interior = m.vec3("interior", defaults.interior),
                                 .wallThickness = m.number("wallThickness", defaults.wallThickness),
                                 .windowSize = {window[0], window[1]},
                                 .windowSill = m.number("windowSill", defaults.windowSill)};
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    const bool ok = finiteVec3(desc.interior) && desc.interior.x > 0.0F && desc.interior.y > 0.0F &&
                    desc.interior.z > 0.0F && std::isfinite(desc.wallThickness) &&
                    desc.wallThickness > 0.0F && std::isfinite(desc.windowSize.x) &&
                    std::isfinite(desc.windowSize.y) && std::isfinite(desc.windowSill) &&
                    desc.windowSize.x > 0.0F && desc.windowSize.y > 0.0F &&
                    desc.windowSill >= 0.0F && desc.windowSize.x <= desc.interior.x &&
                    desc.windowSill + desc.windowSize.y <= desc.interior.y;
    if (!ok) {
        return makeError(ErrorCode::InvalidArgument,
                         "room requires finite positive interior, wallThickness and windowSize, "
                         "non-negative windowSill, and window fitting inside the interior wall");
    }
    return runtime::makeRoom(desc);
}

[[nodiscard]] Result<runtime::MeshBuffers> boxMesh(const yyjson_val* recipe) {
    Members m(recipe, "box", {"shape", "material", "min", "max"});
    const Vec3 min = m.vec3("min", {-0.5F, -0.5F, -0.5F});
    const Vec3 max = m.vec3("max", {0.5F, 0.5F, 0.5F});
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (!finiteVec3(min) || !finiteVec3(max) || min.x >= max.x || min.y >= max.y ||
        min.z >= max.z) {
        return makeError(ErrorCode::InvalidArgument,
                         "box requires finite min and max with min < max on every axis");
    }
    runtime::MeshBuffers mesh;
    runtime::appendBox(mesh, min, max);
    return mesh;
}

} // namespace

Result<runtime::MeshBuffers> procMesh(const yyjson_val* recipe) {
    if (!yyjson_is_obj(recipe)) {
        return makeError(ErrorCode::InvalidArgument, "recipe: expected an object");
    }
    const yyjson_val* shapeValue = yyjson_obj_get(recipe, "shape");
    const std::string_view shape =
        yyjson_is_str(shapeValue)
            ? std::string_view(yyjson_get_str(shapeValue), yyjson_get_len(shapeValue))
            : std::string_view{};
    if (shape == "room") {
        return roomMesh(recipe);
    }
    if (shape == "box") {
        return boxMesh(recipe);
    }
    if (shape == "sphere") {
        Members m(recipe, std::string(shape), {"shape", "material", "radius", "rings", "segments"});
        const float radius = m.number("radius", 0.5F);
        const float rings = m.number("rings", 16.0F);
        const float segments = m.number("segments", 32.0F);
        if (auto valid = m.result(); !valid) {
            return std::unexpected(valid.error());
        }
        if (!std::isfinite(radius) || radius <= 0.0F || !std::isfinite(rings) || rings < 2.0F ||
            rings > 1024.0F || std::trunc(rings) != rings || !std::isfinite(segments) ||
            segments < 3.0F || segments > 1024.0F || std::trunc(segments) != segments) {
            return makeError(
                ErrorCode::InvalidArgument,
                "sphere requires positive radius, integer rings 2..1024, and segments 3..1024");
        }
        return runtime::makeSphere(radius, static_cast<std::uint32_t>(rings),
                                   static_cast<std::uint32_t>(segments));
    }
    if (shape == "plane") {
        Members m(recipe, std::string(shape), {"shape", "material", "size"});
        const float size = m.number("size", 1.0F);
        if (auto valid = m.result(); !valid) {
            return std::unexpected(valid.error());
        }
        if (!std::isfinite(size) || size <= 0.0F) {
            return makeError(ErrorCode::InvalidArgument, "plane requires finite positive size");
        }
        return runtime::makePlane(size);
    }
    if (shape == "prism") {
        Members m(recipe, std::string(shape), {"shape", "material", "side", "length"});
        const float side = m.number("side", 1.0F);
        const float length = m.number("length", 1.0F);
        if (auto valid = m.result(); !valid) {
            return std::unexpected(valid.error());
        }
        if (!std::isfinite(side) || side <= 0.0F || !std::isfinite(length) || length <= 0.0F) {
            return makeError(ErrorCode::InvalidArgument, "prism requires positive side and length");
        }
        return runtime::makePrism(side, length);
    }
    if (shape == "panel") {
        const Members m(recipe, std::string(shape), {"shape", "material"});
        return checked(m, runtime::makePanel());
    }
    return denseMesh(recipe, shape);
}

Result<runtime::cooked::Material> procMaterial(const yyjson_val* material) {
    Members m(material, "material",
              {"baseColor",
               "emissive",
               "metallic",
               "roughness",
               "doubleSided",
               "ior",
               "specular",
               "specularColor",
               "transmission",
               "thickness",
               "attenuationDistance",
               "attenuationColor",
               "dispersion",
               "clearcoat",
               "clearcoatRoughness",
               "sheenColor",
               "sheenRoughness",
               "anisotropyStrength",
               "anisotropyRotation",
               "iridescence",
               "iridescenceIor",
               "iridescenceThicknessMin",
               "iridescenceThicknessMax",
               "diffuseTransmission",
               "diffuseTransmissionColor",
               "subsurfaceRadius",
               "waveSlope",
               "waveLength",
               "acoustic"});
    const runtime::cooked::Material d{};
    const auto color = m.numbers<4>("baseColor", {d.baseColorFactor.x, d.baseColorFactor.y,
                                                  d.baseColorFactor.z, d.baseColorFactor.w});
    const float doubleSided = m.number("doubleSided", 0.0F);
    const std::string_view named = m.text("acoustic");
    const auto acoustic = acousticPreset(named.empty() ? "auto" : named);
    if (!acoustic) {
        return makeError(acoustic.error().code, "material.acoustic: " + acoustic.error().message);
    }
    const runtime::cooked::Material out{
        .baseColorFactor = {color[0], color[1], color[2], color[3]},
        .emissive = m.vec3("emissive", d.emissive),
        .metallic = m.number("metallic", d.metallic),
        .roughness = m.number("roughness", d.roughness),
        .specular = m.number("specular", d.specular),
        .doubleSided = doubleSided != 0.0F ? 1U : 0U,
        .ior = m.number("ior", d.ior),
        .specularColor = m.vec3("specularColor", d.specularColor),
        .transmission = m.number("transmission", d.transmission),
        .thickness = m.number("thickness", d.thickness),
        .attenuationDistance = m.number("attenuationDistance", d.attenuationDistance),
        .attenuationColor = m.vec3("attenuationColor", d.attenuationColor),
        .dispersion = m.number("dispersion", d.dispersion),
        .clearcoat = m.number("clearcoat", d.clearcoat),
        .clearcoatRoughness = m.number("clearcoatRoughness", d.clearcoatRoughness),
        .sheenColor = m.vec3("sheenColor", d.sheenColor),
        .sheenRoughness = m.number("sheenRoughness", d.sheenRoughness),
        .anisotropyStrength = m.number("anisotropyStrength", d.anisotropyStrength),
        .anisotropyRotation = m.number("anisotropyRotation", d.anisotropyRotation),
        .iridescence = m.number("iridescence", d.iridescence),
        .iridescenceIor = m.number("iridescenceIor", d.iridescenceIor),
        .iridescenceThicknessMin = m.number("iridescenceThicknessMin", d.iridescenceThicknessMin),
        .iridescenceThicknessMax = m.number("iridescenceThicknessMax", d.iridescenceThicknessMax),
        .diffuseTransmission = m.number("diffuseTransmission", d.diffuseTransmission),
        .diffuseTransmissionColor = m.vec3("diffuseTransmissionColor", d.diffuseTransmissionColor),
        .subsurfaceRadius = m.vec3("subsurfaceRadius", d.subsurfaceRadius),
        .waveSlope = m.number("waveSlope", d.waveSlope),
        .waveLength = m.number("waveLength", d.waveLength),
        .acoustic = *acoustic,
    };
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    const auto finite = [](float v) { return std::isfinite(v); };
    const Vec3& e = out.emissive;
    const bool valid =
        unit(color[0]) && unit(color[1]) && unit(color[2]) && unit(color[3]) && finite(e.x) &&
        finite(e.y) && finite(e.z) && e.x >= 0.0F && e.y >= 0.0F && e.z >= 0.0F &&
        unit(out.metallic) && unit(out.roughness) && unit(out.specular) &&
        (doubleSided == 0.0F || doubleSided == 1.0F) && finite(out.ior) && out.ior >= 1.0F &&
        unitColor(out.specularColor) && unit(out.transmission) && finite(out.thickness) &&
        out.thickness >= 0.0F && finite(out.attenuationDistance) &&
        out.attenuationDistance >= 0.0F && unitColor(out.attenuationColor) &&
        finite(out.dispersion) && out.dispersion >= 0.0F && unit(out.clearcoat) &&
        unit(out.clearcoatRoughness) && unitColor(out.sheenColor) && unit(out.sheenRoughness) &&
        unit(out.anisotropyStrength) && finite(out.anisotropyRotation) && unit(out.iridescence) &&
        finite(out.iridescenceIor) && out.iridescenceIor >= 1.0F &&
        finite(out.iridescenceThicknessMin) && out.iridescenceThicknessMin >= 0.0F &&
        finite(out.iridescenceThicknessMax) &&
        out.iridescenceThicknessMax >= out.iridescenceThicknessMin &&
        unit(out.diffuseTransmission) && unitColor(out.diffuseTransmissionColor) &&
        finite(out.subsurfaceRadius.x) && finite(out.subsurfaceRadius.y) &&
        finite(out.subsurfaceRadius.z) && out.subsurfaceRadius.x >= 0.0F &&
        out.subsurfaceRadius.y >= 0.0F && out.subsurfaceRadius.z >= 0.0F && unit(out.waveSlope) &&
        out.waveLength >= 0.01F && out.waveLength <= 100.0F;
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "material: colors and factors in [0, 1], emissive finite and >= 0, "
                         "doubleSided 0 or 1, ior and iridescenceIor >= 1, thickness, "
                         "attenuationDistance, dispersion and subsurfaceRadius >= 0, and "
                         "iridescence thickness 0 <= min <= max, waveSlope in [0, 1] and "
                         "waveLength in [0.01, 100]");
    }
    return out;
}

} // namespace kagami::cooker
