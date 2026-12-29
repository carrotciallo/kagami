// SPDX-License-Identifier: Apache-2.0
#include "cook_toon.hpp"

#include "json_members.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::cooked::ToonMaterial;
using runtime::cooked::ToonModel;

using ModelName = std::pair<std::string_view, ToonModel>;
constexpr std::array kModels{ModelName{"generic", ToonModel::Generic},
                             ModelName{"face", ToonModel::Face},
                             ModelName{"hair", ToonModel::Hair}};

/// A glTF textureInfo: {"index", "texCoord", and "scale" for the shading shift}.
[[nodiscard]] Result<std::optional<MToonTexture>>
textureInfo(const yyjson_val* info, const std::string& path, float* scale = nullptr) {
    if (info == nullptr) {
        return std::nullopt;
    }
    Members m(info, path, {"index", "texCoord", "scale", "extensions", "extras"});
    const float index = m.number("index", -1.0F);
    const float texcoord = m.number("texCoord", 0.0F);
    if (scale != nullptr) {
        *scale = m.number("scale", *scale);
    }
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    const auto whole = [](float v) { return v >= 0.0F && v < 65536.0F && std::floor(v) == v; };
    if (!whole(index) || !whole(texcoord)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: index and texCoord must be integers >= 0", path));
    }
    return MToonTexture{.index = static_cast<std::size_t>(index),
                        .texcoord = static_cast<std::size_t>(texcoord)};
}

/// Applies one material's override object to `t`.
[[nodiscard]] Result<void> applyOverride(const yyjson_val* value, const std::string& path,
                                         ToonMaterial& t) {
    Members m(value, path,
              {"model",
               "shadeColor",
               "shadingShift",
               "shadingToony",
               "shadingShiftTextureScale",
               "giEqualization",
               "rimColor",
               "rimLightingMix",
               "rimFresnelPower",
               "rimLift",
               "shadeMultiplyTexture",
               "shadingShiftTexture",
               "rimMultiplyTexture",
               "shadowMaskTexture",
               "shadowStrength",
               "faceTexture",
               "highlightShiftTexture",
               "highlightShiftTextureScale",
               "primaryColor",
               "primaryShift",
               "primaryExponent",
               "secondaryColor",
               "secondaryShift",
               "secondaryExponent",
               "specularStrength",
               "specularToony",
               "outlineWidth",
               "outlineColor",
               "depthRimWidth",
               "depthRimColor",
               "throughHair"});
    const std::string_view model = m.text("model");
    t.shadeColor = m.vec3("shadeColor", t.shadeColor);
    t.shadingShift = m.number("shadingShift", t.shadingShift);
    t.shadingToony = m.number("shadingToony", t.shadingToony);
    t.shadingShiftTextureScale = m.number("shadingShiftTextureScale", t.shadingShiftTextureScale);
    t.giEqualization = m.number("giEqualization", t.giEqualization);
    t.rimColor = m.vec3("rimColor", t.rimColor);
    t.rimLightingMix = m.number("rimLightingMix", t.rimLightingMix);
    t.rimFresnelPower = m.number("rimFresnelPower", t.rimFresnelPower);
    t.rimLift = m.number("rimLift", t.rimLift);
    t.shadowStrength = m.number("shadowStrength", t.shadowStrength);
    t.highlightShiftTextureScale =
        m.number("highlightShiftTextureScale", t.highlightShiftTextureScale);
    t.primaryColor = m.vec3("primaryColor", t.primaryColor);
    t.primaryShift = m.number("primaryShift", t.primaryShift);
    t.primaryExponent = m.number("primaryExponent", t.primaryExponent);
    t.secondaryColor = m.vec3("secondaryColor", t.secondaryColor);
    t.secondaryShift = m.number("secondaryShift", t.secondaryShift);
    t.secondaryExponent = m.number("secondaryExponent", t.secondaryExponent);
    t.specularStrength = m.number("specularStrength", t.specularStrength);
    t.specularToony = m.number("specularToony", t.specularToony);
    t.outlineWidth = m.number("outlineWidth", t.outlineWidth);
    t.outlineColor = m.vec3("outlineColor", t.outlineColor);
    t.depthRimWidth = m.number("depthRimWidth", t.depthRimWidth);
    t.depthRimColor = m.vec3("depthRimColor", t.depthRimColor);
    t.throughHair = m.number("throughHair", t.throughHair);
    const std::array<std::pair<const char*, Guid*>, 6> textures{
        {{"shadeMultiplyTexture", &t.shadeMultiplyTexture},
         {"shadingShiftTexture", &t.shadingShiftTexture},
         {"rimMultiplyTexture", &t.rimMultiplyTexture},
         {"shadowMaskTexture", &t.shadowMaskTexture},
         {"faceTexture", &t.faceTexture},
         {"highlightShiftTexture", &t.highlightShiftTexture}}};
    for (const auto& [field, guid] : textures) {
        const std::string_view text = m.text(field);
        if (text.empty()) {
            continue;
        }
        const std::optional<Guid> parsed = parseGuid(text);
        if (!parsed || parsed->isNull()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}.{}: expected a texture GUID", path, field));
        }
        *guid = *parsed;
    }
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (!model.empty()) {
        const std::span models(kModels);
        const auto known = std::ranges::find(models, model, &ModelName::first);
        if (known == models.end()) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("{}.model: unknown model '{}' (generic, face, hair)", path, model));
        }
        t.model = known->second;
    }
    if (auto valid = runtime::validateToon(t); !valid) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: {}", path, valid.error().message));
    }
    return {};
}

} // namespace

Result<MToonImport> parseMToon(std::string_view json, std::uint32_t material) {
    auto doc = json::read(json);
    if (!doc) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("VRMC_materials_mtoon: {}", doc.error().message));
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    const std::string path = "VRMC_materials_mtoon";
    // The extension's closed key set; the keys after "rimLiftFactor" are read but not imported.
    Members m(root, path,
              {"specVersion",
               "shadeColorFactor",
               "shadeMultiplyTexture",
               "shadingShiftFactor",
               "shadingShiftTexture",
               "shadingToonyFactor",
               "giEqualizationFactor",
               "parametricRimColorFactor",
               "rimMultiplyTexture",
               "rimLightingMixFactor",
               "parametricRimFresnelPowerFactor",
               "parametricRimLiftFactor",
               "transparentWithZWrite",
               "renderQueueOffsetNumber",
               "matcapFactor",
               "matcapTexture",
               "outlineWidthMode",
               "outlineWidthFactor",
               "outlineWidthMultiplyTexture",
               "outlineColorFactor",
               "outlineLightingMixFactor",
               "uvAnimationMaskTexture",
               "uvAnimationScrollXSpeedFactor",
               "uvAnimationScrollYSpeedFactor",
               "uvAnimationRotationSpeedFactor",
               "extensions",
               "extras"});
    const ToonMaterial defaults{};
    MToonImport out{.toon = {
                        .material = material,
                        .model = ToonModel::Generic,
                        .shadeColor = m.vec3("shadeColorFactor", defaults.shadeColor),
                        .shadingShift = m.number("shadingShiftFactor", defaults.shadingShift),
                        .shadingToony = m.number("shadingToonyFactor", defaults.shadingToony),
                        .shadingShiftTextureScale = defaults.shadingShiftTextureScale,
                        .giEqualization = m.number("giEqualizationFactor", defaults.giEqualization),
                        .rimColor = m.vec3("parametricRimColorFactor", defaults.rimColor),
                        .rimLightingMix = m.number("rimLightingMixFactor", defaults.rimLightingMix),
                        .rimFresnelPower =
                            m.number("parametricRimFresnelPowerFactor", defaults.rimFresnelPower),
                        .rimLift = m.number("parametricRimLiftFactor", defaults.rimLift),
                        .specularStrength = 0.0F, // MToon has no specular term.
                    }};
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    auto shade =
        textureInfo(yyjson_obj_get(root, "shadeMultiplyTexture"), path + ".shadeMultiplyTexture");
    auto shift = textureInfo(yyjson_obj_get(root, "shadingShiftTexture"),
                             path + ".shadingShiftTexture", &out.toon.shadingShiftTextureScale);
    auto rim =
        textureInfo(yyjson_obj_get(root, "rimMultiplyTexture"), path + ".rimMultiplyTexture");
    for (const auto* texture : {&shade, &shift, &rim}) {
        if (!*texture) {
            return std::unexpected(texture->error());
        }
    }
    out.shadeMultiply = *shade;
    out.shadingShift = *shift;
    out.rimMultiply = *rim;
    if (auto valid = runtime::validateToon(out.toon); !valid) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: {}", path, valid.error().message));
    }
    return out;
}

Result<ToonMaterial> parseToonMaterial(const yyjson_val* value, const std::string& path) {
    ToonMaterial toon{.material = 0};
    if (auto applied = applyOverride(value, path, toon); !applied) {
        return std::unexpected(applied.error());
    }
    return toon;
}

Result<void> applyToonOverrides(const yyjson_val* overrides, std::span<const std::string> names,
                                std::vector<ToonMaterial>& toon) {
    if (overrides == nullptr) {
        return {};
    }
    if (!yyjson_is_obj(overrides)) {
        return makeError(ErrorCode::InvalidArgument, "toon: expected an object");
    }
    yyjson_obj_iter iter = yyjson_obj_iter_with(overrides);
    while (yyjson_val* key = yyjson_obj_iter_next(&iter)) {
        const yyjson_val* value = yyjson_obj_iter_get_val(key);
        const std::string name(yyjson_get_str(key), yyjson_get_len(key));
        const std::string path = std::format("toon.{}", name);
        const auto matches = std::ranges::count(names, name);
        if (name.empty() || matches != 1) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: {} model materials have this name (need one)", path,
                                         name.empty() ? 0 : matches));
        }
        const auto material =
            static_cast<std::uint32_t>(std::ranges::find(names, name) - names.begin());
        auto slot = std::ranges::lower_bound(toon, material, {}, &ToonMaterial::material);
        if (slot == toon.end() || slot->material != material) {
            slot = toon.insert(slot, ToonMaterial{.material = material});
        }
        if (auto applied = applyOverride(value, path, *slot); !applied) {
            return applied;
        }
    }
    return {};
}

} // namespace kagami::cooker
