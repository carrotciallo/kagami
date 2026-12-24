// SPDX-License-Identifier: Apache-2.0
#include "cook_scene.hpp"

#include <kagami/runtime/components.hpp>

#include <algorithm>
#include <cstddef>
#include <format>
#include <string_view>

namespace kagami::cooker {

Result<std::vector<Guid>> sceneDependencies(const runtime::Registry& scene, yyjson_val const* meta,
                                            const std::string& file) {
    std::vector<Guid> out;
    const auto add = [&out](const Guid& guid) {
        if (!guid.isNull()) {
            out.push_back(guid);
        }
    };
    scene.each<const runtime::Model>(
        [&out](runtime::Entity, const runtime::Model& model) { out.push_back(model.asset); });
    scene.each<const runtime::Light>([&add](runtime::Entity, const runtime::Light& light) {
        add(light.ies);
        add(light.gobo);
    });
    scene.each<const runtime::ParticleEmitter>(
        [&add](runtime::Entity, const runtime::ParticleEmitter& emitter) { add(emitter.texture); });
    scene.each<const runtime::AudioSource>(
        [&add](runtime::Entity, const runtime::AudioSource& audio) { add(audio.sound); });
    add(scene.resource<runtime::Music>().asset);
    scene.each<const runtime::AnimationGraph>(
        [&add](runtime::Entity, const runtime::AnimationGraph& motion) { add(motion.graph); });
    scene.each<const runtime::Sequence>(
        [&add](runtime::Entity, const runtime::Sequence& sequence) { add(sequence.asset); });
    scene.each<const runtime::Decal>([&add](runtime::Entity, const runtime::Decal& decal) {
        add(decal.texture);
        add(decal.normalTexture);
    });
    scene.each<const runtime::RigidBody>([&add](runtime::Entity, const runtime::RigidBody& body) {
        add(body.collider);
        add(body.material);
    });
    scene.each<const runtime::Script>([&add](runtime::Entity, const runtime::Script& script) {
        const std::string_view name(script.name.data(), script.name.size());
        add(parseGuid(name.substr(0, name.find('\0'))).value_or(Guid{}));
    });

    yyjson_val const* preload = yyjson_obj_get(meta, "preload");
    if (preload != nullptr && !yyjson_is_arr(preload)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format(R"({}: "preload" is a list of GUIDs)", file));
    }
    for (std::size_t i = 0; i < yyjson_arr_size(preload); ++i) {
        yyjson_val const* item = yyjson_arr_get(preload, i);
        const auto guid = parseGuid(yyjson_is_str(item) ? yyjson_get_str(item) : "");
        if (!guid || guid->isNull()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: preload[{}] is not a GUID", file, i));
        }
        out.push_back(*guid);
    }
    std::ranges::sort(out);
    out.erase(std::ranges::unique(out).begin(), out.end());
    return out;
}

} // namespace kagami::cooker
