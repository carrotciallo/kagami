// SPDX-License-Identifier: Apache-2.0
// Source-scene migrations (docs/data_model.md §3): one JSON-DOM rewrite per schema version step.
// Each step checks only the keys it moves; parseSceneJson validates values afterwards.

#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <utility>

namespace kagami::runtime {
namespace {

using KeyMap = std::span<const std::pair<std::string_view, std::string_view>>;

std::unexpected<Error> invalid(const std::string& path, std::string_view what) {
    return makeError(ErrorCode::InvalidArgument, std::format("v1 {}: {}", path, what));
}

/// Copies every member of `src` into a new object under its renamed key; unknown keys fail.
Result<yyjson_mut_val*> renamed(yyjson_mut_doc* doc, yyjson_val const* src, KeyMap keys,
                                const std::string& path) {
    if (!yyjson_is_obj(src)) {
        return invalid(path, "expected an object");
    }
    yyjson_mut_val* out = yyjson_mut_obj(doc);
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(src);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        const auto it =
            std::ranges::find(keys, name, &std::pair<std::string_view, std::string_view>::first);
        if (it == keys.end()) {
            return invalid(path + "." + std::string(name), "unknown key");
        }
        yyjson_mut_obj_add(out, yyjson_mut_strn(doc, it->second.data(), it->second.size()),
                           yyjson_val_mut_copy(doc, yyjson_obj_iter_get_val(key)));
    }
    return out;
}

constexpr std::array<std::pair<std::string_view, std::string_view>, 3> kTransformKeys{
    {{"position", "position"}, {"rotation", "rotation"}, {"scale", "scale"}}};
constexpr std::array<std::pair<std::string_view, std::string_view>, 6> kLightKeys{
    {{"type", "kind"},
     {"intensity", "intensity"},
     {"color", "color"},
     {"inner_cone", "innerCone"},
     {"outer_cone", "outerCone"},
     {"size", "size"}}};
constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kSpinKeys{
    {{"axis", "axis"}, {"radians_per_second", "radiansPerSecond"}}};
constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kCameraKeys{
    {{"position", "position"},
     {"rotation", "rotation"},
     {"vertical_fov", "verticalFov"},
     {"ev100", "ev100"}}};
constexpr std::array<std::pair<std::string_view, std::string_view>, 3> kLightKinds{
    {{"directional", "Directional"}, {"spot", "Spot"}, {"rect", "Rect"}}};

/// v1 light: lower-case `type` names become LightKind enumerator names.
Result<yyjson_mut_val*> migrateLight(yyjson_mut_doc* doc, yyjson_val const* src,
                                     const std::string& path) {
    auto light = renamed(doc, src, kLightKeys, path);
    if (!light) {
        return light;
    }
    yyjson_mut_val* kind = yyjson_mut_obj_get(*light, "kind");
    if (kind == nullptr) {
        return *light;
    }
    const std::string_view name =
        yyjson_mut_is_str(kind)
            ? std::string_view(yyjson_mut_get_str(kind), yyjson_mut_get_len(kind))
            : std::string_view();
    for (const auto& [from, to] : kLightKinds) {
        if (from == name) {
            yyjson_mut_set_strn(kind, to.data(), to.size());
            return *light;
        }
    }
    return invalid(path + ".type", "expected directional, spot or rect");
}

/// v1 entity: flat `name`, `transform`, `asset` (library name), `light`, `spin`.
Result<yyjson_mut_val*> migrateEntity(yyjson_mut_doc* doc, yyjson_val const* src,
                                      const std::string& path) {
    if (!yyjson_is_obj(src)) {
        return invalid(path, "expected an object");
    }
    yyjson_mut_val* entity = yyjson_mut_obj(doc);
    yyjson_mut_val* components = yyjson_mut_obj(doc);
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(src);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::string name(yyjson_get_str(key), yyjson_get_len(key));
        const std::string memberPath = std::format("{}.{}", path, name);
        yyjson_val const* value = yyjson_obj_iter_get_val(key);
        Result<yyjson_mut_val*> component = nullptr;
        const char* target = nullptr;
        if (name == "id") {
            yyjson_mut_obj_add_val(doc, entity, "id", yyjson_val_mut_copy(doc, value));
            continue;
        }
        if (name == "name") {
            target = "Name";
            component = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_val(doc, *component, "value", yyjson_val_mut_copy(doc, value));
        } else if (name == "asset") {
            if (!yyjson_is_str(value)) {
                return invalid(memberPath, "expected an asset name");
            }
            // Legacy names are mapped to the deterministic GUID convention used by migration.
            const std::string guid = toString(deriveGuid(Guid{}, yyjson_get_str(value)));
            target = "Model";
            component = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strncpy(doc, *component, "asset", guid.data(), guid.size());
        } else if (name == "transform") {
            target = "Transform";
            component = renamed(doc, value, kTransformKeys, memberPath);
        } else if (name == "light") {
            target = "Light";
            component = migrateLight(doc, value, memberPath);
        } else if (name == "spin") {
            target = "Spin";
            component = renamed(doc, value, kSpinKeys, memberPath);
        } else {
            return invalid(memberPath, "unknown key");
        }
        if (!component) {
            return component;
        }
        yyjson_mut_obj_add_val(doc, components, target, *component);
    }
    yyjson_mut_obj_add_val(doc, entity, "components", components);
    return entity;
}

/// v1 → v2: entity members move under `components`; `camera` and `environment` become resources.
Result<json::MutDoc> migrateV1(yyjson_val const* root) {
    json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_val* out = yyjson_mut_obj(doc.get());
    yyjson_mut_doc_set_root(doc.get(), out);
    yyjson_mut_obj_add_uint(doc.get(), out, "schema_version", 2);
    yyjson_mut_val* resources = yyjson_mut_obj(doc.get());
    yyjson_mut_val* entities = yyjson_mut_arr(doc.get());
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(root);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::string name(yyjson_get_str(key), yyjson_get_len(key));
        yyjson_val const* value = yyjson_obj_iter_get_val(key);
        if (name == "schema_version") {
            continue;
        }
        if (name == "camera") {
            auto camera = renamed(doc.get(), value, kCameraKeys, name);
            if (!camera) {
                return std::unexpected(camera.error());
            }
            yyjson_mut_obj_add_val(doc.get(), resources, "Camera", *camera);
        } else if (name == "environment") {
            yyjson_mut_val* environment = yyjson_mut_obj(doc.get());
            yyjson_mut_obj_add_val(doc.get(), environment, "radiance",
                                   yyjson_val_mut_copy(doc.get(), value));
            yyjson_mut_obj_add_val(doc.get(), resources, "Environment", environment);
        } else if (name == "entities") {
            if (!yyjson_is_arr(value)) {
                return invalid(name, "expected an array");
            }
            for (std::size_t i = 0; i < yyjson_arr_size(value); ++i) {
                auto entity = migrateEntity(doc.get(), yyjson_arr_get(value, i),
                                            std::format("entities[{}]", i));
                if (!entity) {
                    return std::unexpected(entity.error());
                }
                yyjson_mut_arr_append(entities, *entity);
            }
        } else {
            return invalid(name, "unknown top-level key");
        }
    }
    yyjson_mut_obj_add_val(doc.get(), out, "resources", resources);
    yyjson_mut_obj_add_val(doc.get(), out, "entities", entities);
    return doc;
}

} // namespace

Result<std::string> migrateSceneJson(std::string_view json) {
    auto doc = json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    yyjson_val const* root = yyjson_doc_get_root(doc->get());
    const std::uint64_t version = yyjson_get_uint(yyjson_obj_get(root, "schema_version"));
    if (!yyjson_is_obj(root) || version == 0 || version > kSchemaVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("scene schema_version must be 1..{}", kSchemaVersion));
    }
    if (version == kSchemaVersion) {
        return std::string(json);
    }
    // Add a step here per schema version bump.
    static_assert(kSchemaVersion == 33, "add a migration step for the new schema version");
    json::MutDoc migrated(yyjson_doc_mut_copy(doc->get(), nullptr));
    if (version == 1) {
        auto v2 = migrateV1(root);
        if (!v2) {
            return std::unexpected(v2.error());
        }
        migrated = std::move(*v2);
    }
    // v2 → v3 (Light `radius`), v3 → v4 (Light `angularRadius`, LightKind `Sun`, Environment
    // `mode`), v4 → v5 (Light `ies`, `gobo`), v5 → v6 (the ParticleEmitter component), v6 → v7
    // (the Fog resource), v7 → v8 (Camera lens and shutter fields), v8 → v9 (the Decal
    // component), v9 → v10 (Light `camera`), v10 → v11 (RigidBody collision groups, shape offset,
    // role, sweep, damping, gravity factor and locked axes; Character collision groups),
    // v11 → v12 (RigidBody `material`, `collider`, `shapeScale`, ShapeKind `Collider`), v12 → v13
    // (RigidBody `reportContacts`), v13 → v14 (Character `reportContacts`, CharacterInput
    // `facing` and `halfHeight`), v14 → v15 (the Joint component), v15 → v16 (Light
    // `response`), v16 → v17 (the Animator component), v17 → v18 (the AudioSource
    // component), v18 → v19 (PreviousTransform `teleports`), v19 → v20 (the Persistent
    // component and the Level resource), v20 → v21 (Animator `rootMotion` and the
    // AnimationGraph component), v21 → v22 (the IkTarget and FootIk components), v22 → v23
    // (the VirtualCamera and CameraRig components, the PreviousCamera and CameraView
    // resources), v23 → v24 (the Sequence component, CameraView `sequence` and `jump`), v24 →
    // v25 (AudioSource `bus`, the AudioMix and Music resources), v25 → v26 (the NavBlocker
    // and NavAgent components, the Navigation resource), v26 → v27 (Camera and VirtualCamera
    // `orthographicHeight`), v27 → v28 (the Mirror component), v28 → v29 (Environment `map`,
    // `strength` and `rotation`), v29 → v30 (the FogVolume component), v30 → v31 (the Flurry
    // component), v31 → v32 (Model `camera`) and v32 → v33 (the MaterialOverride component) add
    // optional fields, components, resources and enumerators only, so only the version changes.
    yyjson_mut_val* out = yyjson_mut_doc_get_root(migrated.get());
    yyjson_mut_obj_put(out, yyjson_mut_str(migrated.get(), "schema_version"),
                       yyjson_mut_uint(migrated.get(), kSchemaVersion));
    return json::write(migrated.get(), YYJSON_WRITE_PRETTY_TWO_SPACES) + '\n';
}

} // namespace kagami::runtime
