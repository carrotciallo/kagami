// SPDX-License-Identifier: Apache-2.0
#include "cook_material.hpp"

#include "cook_acoustic.hpp"
#include "cook_toon.hpp"
#include "json_members.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::cooker {
namespace {

[[nodiscard]] bool unit(float v) {
    return v >= 0.0F && v <= 1.0F;
}

[[nodiscard]] bool unitColor(const Vec3& c) {
    return unit(c.x) && unit(c.y) && unit(c.z);
}

[[nodiscard]] Result<runtime::cooked::AlphaMode> parseAlphaMode(std::string_view text) {
    if (text.empty() || text == "opaque" || text == "Opaque") {
        return runtime::cooked::AlphaMode::Opaque;
    }
    if (text == "mask" || text == "Mask") {
        return runtime::cooked::AlphaMode::Mask;
    }
    if (text == "blend" || text == "Blend") {
        return runtime::cooked::AlphaMode::Blend;
    }
    return makeError(
        ErrorCode::InvalidArgument,
        std::format("material.alphaMode: unknown mode '{}' (opaque, mask, blend)", text));
}

/// Accepts either a boolean (`true`/`false`) or `0`/`1` (matching procMaterial()).
[[nodiscard]] Result<std::uint32_t> parseDoubleSided(const yyjson_val* root) {
    const yyjson_val* value = yyjson_obj_get(root, "doubleSided");
    if (value == nullptr) {
        return 0U;
    }
    if (yyjson_is_bool(value)) {
        return yyjson_get_bool(value) ? 1U : 0U;
    }
    if (yyjson_is_num(value)) {
        const double num = yyjson_get_num(value);
        if (num == 0.0) {
            return 0U;
        }
        if (num == 1.0) {
            return 1U;
        }
    }
    return makeError(ErrorCode::InvalidArgument,
                     "material.doubleSided: expected true, false, 0 or 1");
}

[[nodiscard]] Result<std::uint32_t> parseNeuralSlot(std::string_view name) {
    namespace c = runtime::cooked;
    if (name == "baseColor") {
        return c::kNeuralSlotBaseColor;
    }
    if (name == "normal") {
        return c::kNeuralSlotNormal;
    }
    if (name == "metalRough") {
        return c::kNeuralSlotMetalRough;
    }
    if (name == "emissive") {
        return c::kNeuralSlotEmissive;
    }
    return makeError(ErrorCode::InvalidArgument,
                     std::format("material.neuralMaps: unknown slot '{}' (baseColor, normal, "
                                 "metalRough, emissive)",
                                 name));
}

[[nodiscard]] const Guid& slotTextureGuid(const runtime::cooked::Material& mat,
                                          std::uint32_t slot) {
    namespace c = runtime::cooked;
    if (slot == c::kNeuralSlotBaseColor) {
        return mat.baseColor;
    }
    if (slot == c::kNeuralSlotNormal) {
        return mat.normal;
    }
    if (slot == c::kNeuralSlotMetalRough) {
        return mat.metalRough;
    }
    return mat.emissiveTexture;
}

[[nodiscard]] Result<void> parseNeuralMaps(const yyjson_val* root, runtime::cooked::Material& mat) {
    const yyjson_val* mapsVal = yyjson_obj_get(root, "neuralMaps");
    if (mat.neuralTextureSet.isNull()) {
        if (mapsVal != nullptr) {
            return makeError(ErrorCode::InvalidArgument,
                             "material.neuralMaps requires material.neuralTextureSet");
        }
        return {};
    }
    if (mapsVal == nullptr || !yyjson_is_arr(mapsVal)) {
        return makeError(ErrorCode::InvalidArgument,
                         "material.neuralTextureSet requires material.neuralMaps array (1..4)");
    }
    const std::size_t count = yyjson_arr_size(mapsVal);
    if (count == 0 || count > mat.neuralMapSlots.size()) {
        return makeError(ErrorCode::InvalidArgument,
                         "material.neuralMaps must list between 1 and 4 slot names");
    }
    for (std::size_t index = 0; index < count; ++index) {
        const yyjson_val* item = yyjson_arr_get(mapsVal, index);
        if (!yyjson_is_str(item)) {
            return makeError(ErrorCode::InvalidArgument,
                             "material.neuralMaps entries must be strings");
        }
        const auto slot = parseNeuralSlot(yyjson_get_str(item));
        if (!slot) {
            return std::unexpected(slot.error());
        }
        if (std::ranges::contains(mat.neuralMapSlots, *slot)) {
            return makeError(ErrorCode::InvalidArgument,
                             "material.neuralMaps must not list duplicate slots");
        }
        if (!slotTextureGuid(mat, *slot).isNull()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("material.neuralMaps slot '{}' conflicts with an "
                                         "explicit texture GUID",
                                         yyjson_get_str(item)));
        }
        mat.neuralMapSlots.at(index) = *slot;
    }
    return {};
}

} // namespace

Result<runtime::CookedMaterial> parseMaterialAsset(const yyjson_val* root) {
    if (!yyjson_is_obj(root)) {
        return makeError(ErrorCode::InvalidArgument, "material: expected an object");
    }
    Members m(root, "material",
              {"baseColor",
               "emissive",
               "metallic",
               "roughness",
               "normalScale",
               "specular",
               "alphaMode",
               "alphaCutoff",
               "doubleSided",
               "ior",
               "specularColor",
               "transmission",
               "thickness",
               "attenuationDistance",
               "attenuationColor",
               "dispersion",
               "clearcoat",
               "clearcoatRoughness",
               "clearcoatNormalScale",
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
               "acoustic",
               "baseColorTexture",
               "normalTexture",
               "metalRoughTexture",
               "emissiveTexture",
               "transmissionTexture",
               "thicknessTexture",
               "clearcoatTexture",
               "clearcoatRoughnessTexture",
               "clearcoatNormalTexture",
               "sheenColorTexture",
               "sheenRoughnessTexture",
               "anisotropyTexture",
               "iridescenceTexture",
               "iridescenceThicknessTexture",
               "diffuseTransmissionTexture",
               "diffuseTransmissionColorTexture",
               "neuralTextureSet",
               "neuralMaps",
               "toon"});
    const runtime::cooked::Material d{};
    const auto color = m.numbers<4>("baseColor", {d.baseColorFactor.x, d.baseColorFactor.y,
                                                  d.baseColorFactor.z, d.baseColorFactor.w});
    const std::string_view alphaText = m.text("alphaMode");
    const std::string_view acousticName = m.text("acoustic");
    runtime::cooked::Material mat{
        .baseColorFactor = {color[0], color[1], color[2], color[3]},
        .emissive = m.vec3("emissive", d.emissive),
        .metallic = m.number("metallic", d.metallic),
        .roughness = m.number("roughness", d.roughness),
        .normalScale = m.number("normalScale", d.normalScale),
        .specular = m.number("specular", d.specular),
        .alphaCutoff = m.number("alphaCutoff", d.alphaCutoff),
        .ior = m.number("ior", d.ior),
        .specularColor = m.vec3("specularColor", d.specularColor),
        .transmission = m.number("transmission", d.transmission),
        .thickness = m.number("thickness", d.thickness),
        .attenuationDistance = m.number("attenuationDistance", d.attenuationDistance),
        .attenuationColor = m.vec3("attenuationColor", d.attenuationColor),
        .dispersion = m.number("dispersion", d.dispersion),
        .clearcoat = m.number("clearcoat", d.clearcoat),
        .clearcoatRoughness = m.number("clearcoatRoughness", d.clearcoatRoughness),
        .clearcoatNormalScale = m.number("clearcoatNormalScale", d.clearcoatNormalScale),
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
    };
    const std::array<std::pair<const char*, Guid*>, 17> textures{
        {{"baseColorTexture", &mat.baseColor},
         {"normalTexture", &mat.normal},
         {"metalRoughTexture", &mat.metalRough},
         {"emissiveTexture", &mat.emissiveTexture},
         {"transmissionTexture", &mat.transmissionTexture},
         {"thicknessTexture", &mat.thicknessTexture},
         {"clearcoatTexture", &mat.clearcoatTexture},
         {"clearcoatRoughnessTexture", &mat.clearcoatRoughnessTexture},
         {"clearcoatNormalTexture", &mat.clearcoatNormalTexture},
         {"sheenColorTexture", &mat.sheenColorTexture},
         {"sheenRoughnessTexture", &mat.sheenRoughnessTexture},
         {"anisotropyTexture", &mat.anisotropyTexture},
         {"iridescenceTexture", &mat.iridescenceTexture},
         {"iridescenceThicknessTexture", &mat.iridescenceThicknessTexture},
         {"diffuseTransmissionTexture", &mat.diffuseTransmissionTexture},
         {"diffuseTransmissionColorTexture", &mat.diffuseTransmissionColorTexture},
         {"neuralTextureSet", &mat.neuralTextureSet}}};
    for (const auto& [field, guid] : textures) {
        const std::string_view text = m.text(field);
        if (text.empty()) {
            continue;
        }
        const std::optional<Guid> parsed = parseGuid(text);
        if (!parsed) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("material.{}: expected a texture GUID", field));
        }
        *guid = *parsed;
    }
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (auto neural = parseNeuralMaps(root, mat); !neural) {
        return std::unexpected(neural.error());
    }
    const auto alpha = parseAlphaMode(alphaText);
    if (!alpha) {
        return std::unexpected(alpha.error());
    }
    mat.alphaMode = *alpha;
    const auto doubleSided = parseDoubleSided(root);
    if (!doubleSided) {
        return std::unexpected(doubleSided.error());
    }
    mat.doubleSided = *doubleSided;
    const auto acoustic = acousticPreset(acousticName.empty() ? "auto" : acousticName);
    if (!acoustic) {
        return makeError(acoustic.error().code, "material.acoustic: " + acoustic.error().message);
    }
    mat.acoustic = *acoustic;

    const auto finite = [](float v) { return std::isfinite(v); };
    const Vec3& e = mat.emissive;
    const bool valid =
        unit(color[0]) && unit(color[1]) && unit(color[2]) && unit(color[3]) && finite(e.x) &&
        finite(e.y) && finite(e.z) && e.x >= 0.0F && e.y >= 0.0F && e.z >= 0.0F &&
        unit(mat.metallic) && unit(mat.roughness) && finite(mat.normalScale) &&
        mat.normalScale >= 0.0F && unit(mat.specular) && finite(mat.alphaCutoff) &&
        mat.alphaCutoff >= 0.0F && finite(mat.ior) && mat.ior >= 1.0F &&
        unitColor(mat.specularColor) && unit(mat.transmission) && finite(mat.thickness) &&
        mat.thickness >= 0.0F && finite(mat.attenuationDistance) &&
        mat.attenuationDistance >= 0.0F && unitColor(mat.attenuationColor) &&
        finite(mat.dispersion) && mat.dispersion >= 0.0F && unit(mat.clearcoat) &&
        unit(mat.clearcoatRoughness) && finite(mat.clearcoatNormalScale) &&
        mat.clearcoatNormalScale >= 0.0F && unitColor(mat.sheenColor) && unit(mat.sheenRoughness) &&
        unit(mat.anisotropyStrength) && finite(mat.anisotropyRotation) && unit(mat.iridescence) &&
        finite(mat.iridescenceIor) && mat.iridescenceIor >= 1.0F &&
        finite(mat.iridescenceThicknessMin) && mat.iridescenceThicknessMin >= 0.0F &&
        finite(mat.iridescenceThicknessMax) &&
        mat.iridescenceThicknessMax >= mat.iridescenceThicknessMin &&
        unit(mat.diffuseTransmission) && unitColor(mat.diffuseTransmissionColor) &&
        finite(mat.subsurfaceRadius.x) && finite(mat.subsurfaceRadius.y) &&
        finite(mat.subsurfaceRadius.z) && mat.subsurfaceRadius.x >= 0.0F &&
        mat.subsurfaceRadius.y >= 0.0F && mat.subsurfaceRadius.z >= 0.0F && unit(mat.waveSlope) &&
        mat.waveLength >= 0.01F && mat.waveLength <= 100.0F;
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "material: colors and factors in [0, 1], emissive, normalScale, "
                         "clearcoatNormalScale, alphaCutoff, thickness, attenuationDistance, "
                         "dispersion and subsurfaceRadius finite and >= 0, ior and iridescenceIor "
                         ">= 1, iridescence thickness 0 <= min <= max, waveSlope in [0, 1] and "
                         "waveLength in [0.01, 100]");
    }
    runtime::CookedMaterial out{.material = mat};
    if (const yyjson_val* toonVal = yyjson_obj_get(root, "toon"); toonVal != nullptr) {
        auto toon = parseToonMaterial(toonVal, "material.toon");
        if (!toon) {
            return std::unexpected(toon.error());
        }
        out.toon = *toon;
    }
    return out;
}

std::vector<Guid> materialDependencies(const runtime::CookedMaterial& material) {
    static_assert(sizeof(runtime::cooked::Material) == 488);
    static_assert(sizeof(runtime::cooked::ToonMaterial) == 256);
    std::vector<Guid> dependencies;
    const auto add = [&dependencies](const Guid& guid) {
        if (!guid.isNull()) {
            dependencies.push_back(guid);
        }
    };
    const runtime::cooked::Material& m = material.material;
    for (const Guid& texture :
         {m.baseColor, m.normal, m.metalRough, m.emissiveTexture, m.transmissionTexture,
          m.thicknessTexture, m.clearcoatTexture, m.clearcoatRoughnessTexture,
          m.clearcoatNormalTexture, m.sheenColorTexture, m.sheenRoughnessTexture,
          m.anisotropyTexture, m.iridescenceTexture, m.iridescenceThicknessTexture,
          m.diffuseTransmissionTexture, m.diffuseTransmissionColorTexture, m.neuralTextureSet}) {
        add(texture);
    }
    if (material.toon) {
        const runtime::cooked::ToonMaterial& t = *material.toon;
        for (const Guid& texture :
             {t.shadeMultiplyTexture, t.shadingShiftTexture, t.rimMultiplyTexture,
              t.shadowMaskTexture, t.faceTexture, t.highlightShiftTexture}) {
            add(texture);
        }
    }
    std::ranges::sort(dependencies);
    dependencies.erase(std::ranges::unique(dependencies).begin(), dependencies.end());
    return dependencies;
}

Result<void> cookMaterial(Output& out, const Source& source) {
    const auto doc = parseJson(source.bytes, source.path.string());
    if (!doc) {
        return std::unexpected(doc.error());
    }
    auto material = parseMaterialAsset(yyjson_doc_get_root(doc->get()));
    if (!material) {
        return std::unexpected(material.error());
    }
    std::vector<Guid> dependencies = materialDependencies(*material);
    return out.add(source.guid, {}, runtime::cooked::AssetType::Material,
                   runtime::writeCookedMaterial(*material), std::move(dependencies));
}

} // namespace kagami::cooker
