// SPDX-License-Identifier: Apache-2.0
// Tool catalog: scalar envelopes declared here, struct schemas substituted from the generator.
#include "catalog.hpp"

#include "generated/struct_schemas.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/guid.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <ranges>

namespace kagami::agent_mcp {
namespace {

struct Spec {
    std::string_view name;
    Capability capability;
    Handler handler;
    std::string_view description;
    std::string_view input; ///< JSON Schema; the string "@Name" stands for struct Name's schema.
};

constexpr std::string_view kNoArguments =
    R"({"type":"object","properties":{},"additionalProperties":false})";
constexpr std::string_view kId =
    R"("id":{"type":"integer","minimum":0,"description":"Entity id from scene_describe"})";
constexpr std::string_view kPoint =
    R"({"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3})";

constexpr std::string_view kFilter =
    R"("filter":{"type":"object","additionalProperties":false,"properties":{"groups":{"type":"integer","minimum":0,"maximum":32767,"default":32767,"description":"Bits of collision groups; only bodies in one of them"},"sensors":{"type":"boolean","default":false},"characters":{"type":"boolean","default":true},"ignore":{"type":"array","items":{"type":["integer","string"]},"maxItems":256,"description":"Entity ids or unique names"}}})";
constexpr std::string_view kRotation =
    R"("rotation":{"type":"array","items":{"type":"number"},"minItems":4,"maxItems":4})";

[[nodiscard]] std::string object(std::string_view required, std::string_view properties) {
    return std::format(
        R"({{"type":"object","required":[{}],"additionalProperties":false,"properties":{{{}}}}})",
        required, properties);
}

[[nodiscard]] std::vector<Spec> specs() {
    return {
        {"scene_describe", Capability::Perception, Handler::Describe,
         "Entities with their components (scene-file form), assets with bounds and clips, sounds, "
         "sound cues, music, prefabs, graphs, sequences and scripts by name and GUID, camera, "
         "environment and units. Lengths in meters (double), rotations as unit quaternions "
         "[x,y,z,w], light intensities in the unit of their kind. light_sources reports exposure-"
         "relative luminance for lights with emitting surfaces. Right-handed, +Y up, -Z forward.",
         kNoArguments},
        {"entity_get", Capability::Perception, Handler::GetEntity,
         "One entity's components in scene-file form, plus its world bounds.", ""},
        {"txn_begin", Capability::SceneEdit, Handler::TxnBegin,
         "Open a transaction. Edits apply live but simulation ticks pause until commit or "
         "rollback. Transactions are bounded in commands and time.",
         kNoArguments},
        {"txn_commit", Capability::SceneEdit, Handler::TxnCommit,
         "Commit the open transaction; it is journaled with its id at the current tick.",
         kNoArguments},
        {"txn_rollback", Capability::SceneEdit, Handler::TxnRollback,
         "Discard the open transaction and restore the scene exactly as it was at txn_begin.",
         kNoArguments},
        {"entity_spawn", Capability::SceneEdit, Handler::Spawn,
         "Spawn an entity from components (scene-file form) and optionally a loaded asset. "
         "Returns the new entity id. A Joint is an entity of its own; joint_frame places it where "
         "its entities are now, instead of its anchor, axis and normal fields.",
         ""},
        {"prefab_spawn", Capability::SceneEdit, Handler::SpawnPrefab,
         "Create the entities of a prefab, a cooked scene, moved and turned as a whole about its "
         "origin. name and state replace the Name and ScriptState values of its first entity, "
         "whose id is returned. The camera and environment of the scene are ignored.",
         ""},
        {"level_load", Capability::SceneEdit, Handler::LoadLevel,
         "Replace the world by a cooked scene: every entity but keep goes, and the entities, "
         "camera "
         "and environment of the scene come. Returns the id of its first entity. The resource "
         "Level names what is loaded.",
         ""},
        {"animate", Capability::SceneEdit, Handler::Animate,
         "Drive the animation graph of an entity by name: give it a graph (it starts in the first "
         "state), set parameters, or enter a state at once. The transitions of the graph follow at "
         "the next ticks.",
         ""},
        {"entity_remove", Capability::SceneEdit, Handler::Remove, "Remove an entity.", ""},
        {"camera_look_at", Capability::SceneEdit, Handler::LookAt,
         "Point the camera at a world point (no roll), optionally moving it first.", ""},
        {"scene_save", Capability::AssetWrite, Handler::SaveScene,
         "Write the scene as a source scene JSON file. The path is relative to the project root "
         "or absolute under /tmp/kagami-*, and ends in .json. An editor takes no path: it saves "
         "the scene that is open.",
         ""},
        {"asset_import", Capability::AssetWrite, Handler::ImportAsset,
         "Import an external source asset file into the project root and optionally cook it. "
         "target_path is relative to the project root with a supported cooker extension.",
         ""},
        {"layout_place_on", Capability::SceneEdit, Handler::PlaceOn,
         "Rest an entity on the surface below it (or below [x, z]), keeping its rotation. "
         "Rejected when the new placement would penetrate another body.",
         ""},
        {"layout_next_to", Capability::SceneEdit, Handler::PlaceNextTo,
         "Place an entity beside an anchor entity along a world axis with a gap, resting on the "
         "surface there. Rejected when it would penetrate another body.",
         ""},
        {"layout_row", Capability::SceneEdit, Handler::PlaceRow,
         "Rest entities in a row from [x, z] along a horizontal direction with a center spacing. "
         "All or none are moved; rejected when any would penetrate another body.",
         ""},
        {"query_raycast", Capability::Perception, Handler::Raycast,
         "Closest physics body along a ray: entity id, absolute hit position, normal, distance "
         "and surface name. Queries skip sensors unless the filter asks for them.",
         ""},
        {"query_sweep", Capability::Perception, Handler::Sweep,
         "Closest physics body that a box, sphere or capsule meets when moved from origin along "
         "displacement; distance 0 when it touches one at the start. Result as query_raycast.",
         ""},
        {"query_overlap", Capability::Perception, Handler::Overlap,
         "Entities whose physics bodies an oriented box penetrates deeper than 1 cm.", ""},
        {"query_path", Capability::Perception, Handler::FindPath,
         "Shortest walkable way between two places over the navigation mesh, which "
         "navigation_set turns on: the points to walk to, its length in meters and whether it "
         "reaches the goal; else it ends at the nearest place that a way leads to.",
         ""},
        {"physics_contacts", Capability::Perception, Handler::Contacts,
         "Contact events of the last simulation tick: entities a and b, phase (Enter, Stay, Exit), "
         "sensor, position, normal from a to b, impulse (N s, on Enter) and surface names. Only "
         "sensors and bodies with reportContacts have them. At most 256; total counts all.",
         ""},
        {"audio_voices", Capability::Perception, Handler::AudioVoices,
         "The sounds heard in the last frame, loudest first: entity id and name (none for music "
         "and "
         "sounds that scripts or sequences started), sound, bus, loudness (gain with distance "
         "attenuation), gain, pitch, "
         "and for spatial ones the offset in the listener's frame (+X right, +Y up, -Z forward, "
         "meters). At most 64.",
         kNoArguments},
        {"music_play", Capability::SceneEdit, Handler::PlayMusic,
         "Start music in a state or, when it plays already, change to another state at its next "
         "bar line. Without music: end it.",
         ""},
        {"render_settings", Capability::SceneEdit, Handler::RenderSettings,
         "Read the graphics settings of this session, and set those given: quality (what lighting "
         "costs), render_scale (0: whatever holds frame_rate), frame_rate (Hz, only for a "
         "render_scale of 0) and upscaler. They are no part of the scene, and a file keeps none of "
         "them. "
         "Captures with accumulate_frames above 1 ignore them.",
         ""},
        {"view_capture", Capability::Perception, Handler::Capture,
         "Render the view. Returns an SDR PNG, a false-color luminance PNG (bands relative to "
         "the camera exposure) and scene luminance percentiles in nits. The default "
         "(accumulate_frames 1) is the real-time image players see. accumulate_frames > 1 "
         "averages that many frames of the reference path tracer (1/N, simulation paused, no "
         "denoiser): ground truth, but grainy below about 256 frames, so judge image quality "
         "from the default or from 256+. p99_relative above 32 flags over-driven highlights. "
         "The false-color legend gives the pixel fraction in each band. max is informational only.",
         ""},
        {"script_load", Capability::SceneEdit, Handler::LoadScript,
         "Load, hot-reload or (empty source) unload a Luau script that Script components name. "
         "It defines tick(self), event(self, event) or both. Each simulation tick runs it per "
         "entity, in entity order, in a fresh sandbox: first event for each contact of the last "
         "physics step ({kind='contact', and the fields of kagami.contacts}), each event of its "
         "clip "
         "({kind='animation', name}) and each message that is due ({kind='message', name, value, "
         "from}), then tick. Keep state in components (e.g. "
         "ScriptState.values). A Script.name that is a GUID names a cooked script, which this "
         "tool can replace. API: "
         "kagami.get(id, component) -> table|nil, kagami.set(id, component, fields) for "
         "Transform (no dynamic/static body), Light, Spin, Animator, IkTarget, FootIk, "
         "VirtualCamera, CameraRig, Sequence (not its asset), NavBlocker, NavAgent, "
         "AudioSource, CharacterInput, "
         "ScriptState and the motor, motorTarget, motorLimit, frequency and damping of a Joint; "
         "kagami.raycast(origin, direction, distance, filter?) and kagami.sweep(shape, origin, "
         "displacement, filter?) -> {id, position, normal, distance, surface}|nil; "
         "kagami.overlap(shape, position, filter?) -> up to 64 ids; shape is {shape='Box'|'Sphere'|"
         "'Capsule', halfExtents, radius, halfHeight, offset, offsetRotation}, filter is {groups, "
         "sensors, characters, ignore=id|{ids}}; kagami.contacts(id) -> list of {id, phase, "
         "sensor, position, normal, impulse, surface}; kagami.character(id) -> {ground, groundId, "
         "groundNormal, velocity, halfHeight, surface}|nil; kagami.impulse(id, impulse, point?); "
         "kagami.find_path(from, to) -> list of points, whether they reach to|nil; a NavAgent "
         "walks such a way by itself; "
         "kagami.play_sound(guid, {gain, pitch, position, minDistance, bus}?) for a sound or a "
         "sound cue, without a position at the listener's ears; bus is Music, Ambience, Effects, "
         "Voice or Ui; kagami.mix({music, ambience, effects, voice, ui, duck}) sets fields of the "
         "AudioMix; kagami.music(guid, state?) as music_play, kagami.music() ends it; "
         "kagami.animate(id, {<parameter> = number, state = name}) drives its AnimationGraph; "
         "kagami.send(id, name, {value, delay}?) queues a message for the next tick or delay "
         "seconds later, a timer when id is self, and kagami.cancel(id, name) drops the pending "
         "ones; kagami.spawn(guid, {position, rotation, name, state}?) -> id of the first entity "
         "of a prefab, kagami.remove(id), kagami.teleport(id, {position, rotation}), "
         "kagami.find(name) -> id|nil, kagami.load_level(guid, {keep = {ids}}?), which the host "
         "answers when the assets are loaded; these change the world when the handler returns; "
         "kagami.random() in [0,1); kagami.tick(); kagami.dt. No os/io/debug/print/math.random. "
         "A handler that errors or exceeds its instruction or memory budget is aborted and its "
         "writes for that tick are dropped (see script_errors).",
         ""},
        {"script_errors", Capability::Perception, Handler::ScriptErrors,
         "Recent script failures (tick, entity id, message), oldest first.", kNoArguments},
        {"script_send", Capability::SceneEdit, Handler::SendMessage,
         "Queue a message for the script of an entity: its event(self, event) gets "
         "{kind='message', "
         "name, value} at the next simulation tick, or delay seconds later.",
         ""},
        {"sim_step", Capability::SceneEdit, Handler::Step,
         "Run 1-600 fixed simulation ticks (60 per second: scripts, physics, spin) now, for hosts "
         "whose simulation does not advance on its own, such as an offscreen viewer. Refused "
         "while a transaction is open. A physics failure stops stepping and reports the error "
         "and ticks_done, including the failing tick.",
         ""},
        {"ui_describe", Capability::Perception, Handler::DescribeUi,
         "The live UI: its nodes in document order with id, parent, kind, text, value, whether "
         "they are visible, and their rect [x, y, width, height] in framebuffer pixels, plus the "
         "focused node. Password text is never returned.",
         kNoArguments},
        {"ui_activate", Capability::SceneEdit, Handler::ActivateUi,
         "Focus and press a visible UI node by id: click a button, flip a toggle or submit a text "
         "field. Its actions and scripts run at the next simulation tick.",
         ""},
        {"view_pick", Capability::Perception, Handler::Pick,
         "Pick at normalized view coordinates (u right, v down, both in [0,1]). Returns entity "
         "id, material id and the absolute world position in meters.",
         ""},
    };
}

/// Scalar envelopes too long for the table above.
[[nodiscard]] std::string envelope(std::string_view name) {
    const std::string point(kPoint);
    if (name == "entity_get" || name == "entity_remove") {
        return object(R"("id")", kId);
    }
    if (name == "entity_spawn") {
        return object(
            R"("components")",
            std::format(
                R"("name":{{"type":"string","maxLength":63}},"asset":{{"type":"string","description":"Asset name from scene_describe; adds its Model"}},"components":{{"type":"object","additionalProperties":false,"properties":{{"Transform":"@Transform","Light":"@Light","Spin":"@Spin","RigidBody":"@RigidBody","Character":"@Character","Script":"@Script","ScriptState":"@ScriptState","ParticleEmitter":"@ParticleEmitter","Decal":"@Decal","Mirror":"@Mirror","FogVolume":"@FogVolume","Flurry":"@Flurry","Joint":"@Joint","Animator":"@Animator","AnimationGraph":"@AnimationGraph","IkTarget":"@IkTarget","FootIk":"@FootIk","VirtualCamera":"@VirtualCamera","CameraRig":"@CameraRig","Sequence":"@Sequence","NavBlocker":"@NavBlocker","NavAgent":"@NavAgent","AudioSource":"@AudioSource","Persistent":"@Persistent"}}}},"joint_frame":{{"type":"object","required":["anchor"],"additionalProperties":false,"description":"World space, meters; axis defaults to +Y","properties":{{"anchor":{0},"axis":{0},"normal":{0}}}}})",
                point));
    }
    if (name == "prefab_spawn") {
        return object(
            R"("prefab")",
            std::format(
                R"("prefab":{{"type":"string","description":"GUID or unique name from scene_describe"}},"position":{},{},"name":{{"type":"string","maxLength":63}},"state":{{"type":"array","items":{{"type":"number"}},"maxItems":8}})",
                point, kRotation));
    }
    if (name == "level_load") {
        return object(
            R"("scene")",
            R"("scene":{"type":"string","description":"GUID or unique name from the prefabs of scene_describe"},"keep":{"type":"array","items":{"type":["integer","string"]},"maxItems":64,"description":"Entity ids or unique names that stay"})");
    }
    if (name == "animate") {
        return object(
            R"("id")",
            R"("id":{"type":["integer","string"],"description":"Entity id or unique name"},"graph":{"type":"string","description":"GUID or unique name from the graphs of scene_describe"},"parameters":{"type":"object","additionalProperties":{"type":"number"}},"state":{"type":"string"},"root_motion":{"type":"boolean","description":"Whether the clips move the entity"})");
    }
    if (name == "music_play") {
        return object(
            "",
            R"("music":{"type":"string","description":"GUID or unique name from the music of scene_describe"},"state":{"type":"string","maxLength":63,"description":"The first state by default"})");
    }
    if (name == "script_send") {
        return object(
            R"("id","name")",
            R"("id":{"type":["integer","string"],"description":"Entity id or unique name"},"name":{"type":"string","minLength":1,"maxLength":31},"value":{"type":"number","default":0},"delay":{"type":"number","minimum":0,"maximum":3600,"default":0,"description":"Seconds"})");
    }
    if (name == "script_load") {
        return object(
            R"("name","source")",
            R"("name":{"type":"string","pattern":"^[A-Za-z0-9_.-]{1,63}$"},"source":{"type":"string","maxLength":65536,"description":"Luau defining tick(self) or event(self, event); empty unloads"})");
    }
    if (name == "camera_look_at") {
        return object(R"("target")", std::format(R"("position":{0},"target":{0})", point));
    }
    if (name == "scene_save") {
        return object("", R"("path":{"type":"string","maxLength":256})");
    }
    if (name == "asset_import") {
        return object(
            R"("source_path")",
            R"json("source_path":{"type":"string","minLength":1,"maxLength":1024,"description":"Existing source asset file to import"},"target_path":{"type":"string","minLength":1,"maxLength":256,"description":"Destination path relative to the project root (defaults to source filename)"},"cook":{"type":"boolean","default":true,"description":"Cook the imported asset immediately"})json");
    }
    if (name == "layout_place_on") {
        return object(
            R"("id")",
            std::format(
                R"({},"at":{{"type":"array","items":{{"type":"number"}},"minItems":2,"maxItems":2,"description":"[x, z]; default the current position"}})",
                kId));
    }
    if (name == "layout_next_to") {
        return object(
            R"("id","anchor","side")",
            std::format(
                R"({},"anchor":{{"type":"integer","minimum":0}},"side":{{"enum":["+x","-x","+z","-z"]}},"gap":{{"type":"number","minimum":0,"maximum":100,"default":0.05}})",
                kId));
    }
    if (name == "layout_row") {
        return object(
            R"("ids","start","direction","spacing")",
            R"("ids":{"type":"array","items":{"type":"integer","minimum":0},"minItems":1,"maxItems":64},"start":{"type":"array","items":{"type":"number"},"minItems":2,"maxItems":2,"description":"[x, z]"},"direction":{"type":"array","items":{"type":"number"},"minItems":2,"maxItems":2,"description":"[x, z], normalized"},"spacing":{"type":"number","exclusiveMinimum":0,"maximum":1000})");
    }
    if (name == "query_raycast") {
        return object(
            R"("origin","direction")",
            std::format(
                R"("origin":{0},"direction":{0},"max_distance":{{"type":"number","exclusiveMinimum":0,"maximum":1000000,"default":1000}},{1})",
                point, kFilter));
    }
    if (name == "query_sweep") {
        return object(
            R"("shape","origin","displacement")",
            std::format(
                R"("shape":{{"type":"object","required":["shape"],"additionalProperties":false,"properties":{{"shape":{{"enum":["Box","Sphere","Capsule"]}},"halfExtents":{0},"radius":{{"type":"number","exclusiveMinimum":0,"default":0.5}},"halfHeight":{{"type":"number","exclusiveMinimum":0,"default":0.5,"description":"Capsule, along Y, without the caps"}},"offset":{0}}}}},"origin":{0},"displacement":{0},{1},{2})",
                point, kRotation, kFilter));
    }
    if (name == "physics_contacts") {
        return object(
            "",
            R"("id":{"type":["integer","string"],"description":"Entity id or unique name; only its events"})");
    }
    if (name == "query_overlap") {
        return object(
            R"("center","half_extents")",
            std::format(R"("center":{0},"half_extents":{0},{1},{2})", point, kRotation, kFilter));
    }
    if (name == "query_path") {
        return object(R"("from","to")", std::format(R"("from":{0},"to":{0})", point));
    }
    if (name == "render_settings") {
        return object(
            "",
            R"("quality":{"type":"string","enum":["Low","Medium","High","Ultra"]},"render_scale":{"type":"number","minimum":0,"maximum":1,"description":"0, or 0.5 to 1"},"frame_rate":{"type":"number","minimum":30,"maximum":240},"upscaler":{"type":"string","enum":["TAAU","FSR3","DLSS","DLSS-RR","FSR4","XeSS"],"description":"DLSS needs an NVIDIA GPU, FSR4 a Radeon GPU, and each of them and XeSS a build with its SDK; DLSS-RR also replaces the denoiser"})");
    }
    if (name == "view_capture") {
        return object(
            "",
            R"("accumulate_frames":{"type":"integer","minimum":1,"maximum":4096},"width":{"type":"integer","minimum":16,"maximum":3840},"height":{"type":"integer","minimum":16,"maximum":2160})");
    }
    if (name == "sim_step") {
        return object(R"("ticks")", R"("ticks":{"type":"integer","minimum":1,"maximum":600})");
    }
    if (name == "ui_activate") {
        return object(
            R"("id")",
            R"("id":{"type":"string","minLength":1,"description":"Node id from ui_describe"})");
    }
    KAGAMI_ASSERT(name == "view_pick", "tool without an envelope");
    return object(
        R"("u","v")",
        R"("u":{"type":"number","minimum":0,"maximum":1},"v":{"type":"number","minimum":0,"maximum":1})");
}

/// Replaces every "@Name" string with the generated schema of struct Name.
[[nodiscard]] std::string substitute(std::string text) {
    for (const generated::StructSchema& schema : generated::kStructSchemas) {
        const std::string token = std::format("\"@{}\"", schema.name);
        for (std::size_t at = text.find(token); at != std::string::npos;
             at = text.find(token, at + schema.json.size())) {
            text.replace(at, token.size(), schema.json);
        }
    }
    KAGAMI_ASSERT(!text.contains("\"@"), "unknown struct schema reference");
    return text;
}

[[nodiscard]] json::Doc parseSchema(std::string_view text) {
    auto parsed = json::read(text);
    KAGAMI_ASSERT(parsed.has_value(), "tool input schema must be valid JSON");
    return std::move(*parsed);
}

[[nodiscard]] std::vector<Tool> build() {
    std::vector<Tool> out;
    for (const Spec& spec : specs()) {
        std::string schema =
            substitute(spec.input.empty() ? envelope(spec.name) : std::string(spec.input));
        json::Doc doc = parseSchema(schema);
        out.push_back(Tool{.name = std::string(spec.name),
                           .capability = spec.capability,
                           .handler = spec.handler,
                           .description = std::string(spec.description),
                           .inputSchema = std::move(schema),
                           .schemaDoc = std::move(doc)});
    }
    for (const std::string_view name : settableStructs()) {
        // An index, not an iterator: std::array iterators are pointers in libstdc++ but classes
        // in MSVC's STL.
        const auto& schemas = generated::kStructSchemas;
        const auto index = static_cast<std::size_t>(
            std::ranges::find(schemas, name, &generated::StructSchema::name) - schemas.begin());
        KAGAMI_ASSERT(index < schemas.size(), "settable struct not generated");
        const generated::StructSchema& schema = schemas.at(index);
        const std::string value = std::format(R"("value":"@{}")", name);
        std::string inputSchema = substitute(
            schema.resource ? object(R"("value")", value)
                            : object(R"("id","value")", std::format("{},{}", kId, value)));
        json::Doc doc = parseSchema(inputSchema);
        out.push_back(Tool{.name = std::format("{}_set", schema.key),
                           .capability = Capability::SceneEdit,
                           .handler = Handler::SetStruct,
                           .structName = schema.name,
                           .description = std::format(
                               "Set fields of the {} {}{}; omitted fields keep their value.", name,
                               schema.resource ? "resource" : "component of entity id",
                               schema.resource ? "" : " (scene-file field names)"),
                           .inputSchema = std::move(inputSchema),
                           .schemaDoc = std::move(doc)});
    }
    return out;
}

[[nodiscard]] std::string childPath(std::string_view parent, std::string_view key) {
    return parent.empty() ? std::string(key) : std::format("{}.{}", parent, key);
}

[[nodiscard]] std::string_view textOf(const yyjson_val* value) {
    return {yyjson_get_str(value), yyjson_get_len(value)};
}

[[nodiscard]] bool matchesType(const yyjson_val* value, std::string_view type) {
    if (type == "object") {
        return yyjson_is_obj(value);
    }
    if (type == "array") {
        return yyjson_is_arr(value);
    }
    if (type == "string") {
        return yyjson_is_str(value);
    }
    if (type == "boolean") {
        return yyjson_is_bool(value);
    }
    if (type == "null") {
        return yyjson_is_null(value);
    }
    if (type == "integer") {
        return yyjson_is_int(value);
    }
    if (type == "number") {
        return yyjson_is_num(value) && std::isfinite(yyjson_get_num(value));
    }
    return false;
}

[[nodiscard]] Result<void> checkType(const yyjson_val* value, const yyjson_val* schema,
                                     std::string_view path) {
    const yyjson_val* expected = yyjson_obj_get(schema, "type");
    if (expected == nullptr) {
        return {};
    }
    if (yyjson_is_str(expected)) {
        const std::string_view type = textOf(expected);
        if (matchesType(value, type)) {
            return {};
        }
        return makeError(ErrorCode::InvalidArgument, std::format("{}: expected {}", path, type));
    }
    std::string allowed;
    std::size_t index = 0;
    std::size_t max = 0;
    const yyjson_val* item = nullptr;
    yyjson_arr_foreach(expected, index, max, item) {
        const std::string_view type = textOf(item);
        if (matchesType(value, type)) {
            return {};
        }
        allowed += (allowed.empty() ? "" : " or ") + std::string(type);
    }
    return makeError(ErrorCode::InvalidArgument, std::format("{}: expected {}", path, allowed));
}

[[nodiscard]] Result<void> checkEnum(const yyjson_val* value, const yyjson_val* schema,
                                     std::string_view path) {
    const yyjson_val* choices = yyjson_obj_get(schema, "enum");
    if (choices == nullptr) {
        return {};
    }
    std::string allowed;
    std::size_t index = 0;
    std::size_t max = 0;
    const yyjson_val* item = nullptr;
    yyjson_arr_foreach(choices, index, max, item) {
        if (yyjson_is_str(value) && yyjson_is_str(item) && textOf(value) == textOf(item)) {
            return {};
        }
        allowed += (allowed.empty() ? "" : ", ") + std::string(textOf(item));
    }
    return makeError(ErrorCode::InvalidArgument,
                     std::format("{}: must be one of {}", path, allowed));
}

[[nodiscard]] Result<void> checkPattern(std::string_view text, std::string_view pattern,
                                        std::string_view path) {
    if (pattern ==
        "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$") {
        if (!parseGuid(text).has_value()) {
            return makeError(ErrorCode::InvalidArgument, std::format("{}: expected a GUID", path));
        }
        return {};
    }
    if (pattern == "^[A-Za-z0-9_.-]{1,63}$") {
        const bool valid =
            !text.empty() && text.size() <= 63 && std::ranges::all_of(text, [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                       c == '_' || c == '.' || c == '-';
            });
        if (!valid) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("{}: script names are 1-63 bytes of [A-Za-z0-9_.-]", path));
        }
        return {};
    }
    KAGAMI_ASSERT(false, "unsupported schema pattern");
    return {};
}

[[nodiscard]] Result<void> checkScalarBounds(const yyjson_val* value, const yyjson_val* schema,
                                             std::string_view path) {
    if (yyjson_is_num(value)) {
        const double n = yyjson_get_num(value);
        if (const yyjson_val* min = yyjson_obj_get(schema, "minimum");
            min != nullptr && n < yyjson_get_num(min)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: must be >= {}", path, yyjson_get_num(min)));
        }
        if (const yyjson_val* min = yyjson_obj_get(schema, "exclusiveMinimum");
            min != nullptr && n <= yyjson_get_num(min)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: must be > {}", path, yyjson_get_num(min)));
        }
        if (const yyjson_val* max = yyjson_obj_get(schema, "maximum");
            max != nullptr && n > yyjson_get_num(max)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: must be <= {}", path, yyjson_get_num(max)));
        }
    }
    if (yyjson_is_str(value)) {
        const std::size_t len = yyjson_get_len(value);
        if (const yyjson_val* min = yyjson_obj_get(schema, "minLength");
            min != nullptr && len < yyjson_get_uint(min)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: at least {} bytes", path, yyjson_get_uint(min)));
        }
        if (const yyjson_val* max = yyjson_obj_get(schema, "maxLength");
            max != nullptr && len > yyjson_get_uint(max)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: at most {} bytes", path, yyjson_get_uint(max)));
        }
        if (const yyjson_val* pattern = yyjson_obj_get(schema, "pattern"); pattern != nullptr) {
            const std::string_view text(yyjson_get_str(value), len);
            const std::string_view expected(yyjson_get_str(pattern), yyjson_get_len(pattern));
            if (auto checked = checkPattern(text, expected, path); !checked) {
                return checked;
            }
        }
    }
    return {};
}

struct ValidationFrame {
    const yyjson_val* value;
    const yyjson_val* schema;
    std::string path;
};

[[nodiscard]] Result<void> checkArray(const yyjson_val* value, const yyjson_val* schema,
                                      std::string_view path, std::vector<ValidationFrame>& work) {
    const std::size_t size = yyjson_arr_size(value);
    if (const yyjson_val* min = yyjson_obj_get(schema, "minItems");
        min != nullptr && size < yyjson_get_uint(min)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: needs at least {} items", path, yyjson_get_uint(min)));
    }
    if (const yyjson_val* max = yyjson_obj_get(schema, "maxItems");
        max != nullptr && size > yyjson_get_uint(max)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: at most {} items", path, yyjson_get_uint(max)));
    }
    const yyjson_val* items = yyjson_obj_get(schema, "items");
    if (!yyjson_is_obj(items)) {
        return {};
    }
    for (std::size_t i = size; i > 0; --i) {
        work.push_back(ValidationFrame{.value = yyjson_arr_get(value, i - 1),
                                       .schema = items,
                                       .path = std::format("{}[{}]", path, i - 1)});
    }
    return {};
}

[[nodiscard]] Result<void> checkObject(const yyjson_val* value, const yyjson_val* schema,
                                       std::string_view path, std::vector<ValidationFrame>& work) {
    if (const yyjson_val* required = yyjson_obj_get(schema, "required")) {
        std::size_t index = 0;
        std::size_t max = 0;
        const yyjson_val* item = nullptr;
        yyjson_arr_foreach(required, index, max, item) {
            const std::string_view name = textOf(item);
            if (yyjson_obj_getn(value, name.data(), name.size()) == nullptr) {
                return makeError(ErrorCode::InvalidArgument,
                                 path.empty()
                                     ? std::format("missing required argument '{}'", name)
                                     : std::format("{}: missing required field '{}'", path, name));
            }
        }
    }
    const yyjson_val* properties = yyjson_obj_get(schema, "properties");
    const yyjson_val* additional = yyjson_obj_get(schema, "additionalProperties");
    std::size_t index = 0;
    std::size_t max = 0;
    const yyjson_val* key = nullptr;
    const yyjson_val* member = nullptr;
    yyjson_obj_foreach(value, index, max, key, member) {
        const std::string_view name = textOf(key);
        const yyjson_val* prop = yyjson_is_obj(properties)
                                     ? yyjson_obj_getn(properties, name.data(), name.size())
                                     : nullptr;
        if (prop != nullptr) {
            work.push_back(
                ValidationFrame{.value = member, .schema = prop, .path = childPath(path, name)});
        } else if (yyjson_is_false(additional)) {
            return makeError(ErrorCode::InvalidArgument,
                             path.empty() ? std::format("unknown argument '{}'", name)
                                          : std::format("{}: no such field '{}'", path, name));
        } else if (yyjson_is_obj(additional)) {
            work.push_back(ValidationFrame{
                .value = member, .schema = additional, .path = childPath(path, name)});
        }
    }
    return {};
}

} // namespace

const std::vector<Tool>& tools() {
    static const std::vector<Tool> all = build();
    return all;
}

bool needsGame(Handler handler) noexcept {
    switch (handler) {
    case Handler::Contacts:
    case Handler::AudioVoices:
    case Handler::LoadScript:
    case Handler::ScriptErrors:
    case Handler::LoadLevel:
    case Handler::SendMessage:
    case Handler::Step:
    case Handler::DescribeUi:
    case Handler::ActivateUi:
        return true;
    case Handler::Describe:
    case Handler::GetEntity:
    case Handler::TxnBegin:
    case Handler::TxnCommit:
    case Handler::TxnRollback:
    case Handler::Spawn:
    case Handler::Remove:
    case Handler::SetStruct:
    case Handler::LookAt:
    case Handler::SaveScene:
    case Handler::ImportAsset:
    case Handler::PlaceOn:
    case Handler::PlaceNextTo:
    case Handler::PlaceRow:
    case Handler::Raycast:
    case Handler::Sweep:
    case Handler::Overlap:
    case Handler::FindPath:
    case Handler::RenderSettings:
    case Handler::Capture:
    case Handler::Pick:
    case Handler::SpawnPrefab:
    case Handler::Animate:
    case Handler::PlayMusic:
        return false;
    }
    return false;
}

const Tool* findTool(std::string_view name) {
    std::string canonical(name);
    std::ranges::replace(canonical, '.', '_'); // dotted aliases (Charter §21.2)
    const auto it = std::ranges::find(tools(), canonical, &Tool::name);
    return it != tools().end() ? &*it : nullptr;
}

Result<void> validateArguments(const Tool& tool, const yyjson_val* args) {
    std::vector<ValidationFrame> work;
    work.push_back(ValidationFrame{
        .value = args, .schema = yyjson_doc_get_root(tool.schemaDoc.get()), .path = {}});
    while (!work.empty()) {
        const ValidationFrame frame = std::move(work.back());
        work.pop_back();
        if (auto ok = checkType(frame.value, frame.schema, frame.path); !ok) {
            return ok;
        }
        if (auto ok = checkEnum(frame.value, frame.schema, frame.path); !ok) {
            return ok;
        }
        if (auto ok = checkScalarBounds(frame.value, frame.schema, frame.path); !ok) {
            return ok;
        }
        if (yyjson_is_arr(frame.value)) {
            if (auto ok = checkArray(frame.value, frame.schema, frame.path, work); !ok) {
                return ok;
            }
        } else if (yyjson_is_obj(frame.value)) {
            if (auto ok = checkObject(frame.value, frame.schema, frame.path, work); !ok) {
                return ok;
            }
        }
    }
    return {};
}

} // namespace kagami::agent_mcp
