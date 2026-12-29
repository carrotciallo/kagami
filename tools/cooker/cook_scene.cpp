// SPDX-License-Identifier: Apache-2.0
#include "cook_scene.hpp"

#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/components.hpp>

#include <algorithm>
#include <cstddef>
#include <format>
#include <string_view>

namespace kagami::cooker {

Result<std::vector<Guid>> sceneDependencies(const runtime::Registry& scene, yyjson_val const* meta,
                                            const std::string& file,
                                            std::span<const Guid> prefabs) {
    std::vector<Guid> out;
    for (const runtime::Entity entity : scene.entities()) {
        const std::vector<Guid> named = runtime::assetsOf(scene, entity);
        out.insert(out.end(), named.begin(), named.end());
    }
    for (const Guid& prefab : prefabs) {
        if (!prefab.isNull()) {
            out.push_back(prefab);
        }
    }
    if (const Guid& music = scene.resource<runtime::Music>().asset; !music.isNull()) {
        out.push_back(music);
    }
    if (const Guid& map = scene.resource<runtime::Environment>().map; !map.isNull()) {
        out.push_back(map);
    }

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
