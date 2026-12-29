// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the panels call the entities and the parts of the schema.

#include <kagami/render_2d/ui_icon.hpp>
#include <kagami/runtime/ecs.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace kagami::editor {

enum class Language : std::uint8_t { English, Chinese };

[[nodiscard]] inline std::string say(Language language, std::string_view english,
                                     std::string_view chinese) {
    return std::string(language == Language::Chinese ? chinese : english);
}

/// A component, a field or a value of an enum by its name in the schema: "halfExtents" is
/// "Half extents" and "半尺寸". In English when the table has no Chinese for it.
[[nodiscard]] std::string labelOf(std::string_view schemaName, Language language);
/// Its Name, or its number without one.
[[nodiscard]] std::string labelOf(const runtime::Registry& scene, runtime::Entity entity);
[[nodiscard]] render_2d::UiIcon iconOf(const runtime::Registry& scene, runtime::Entity entity);

} // namespace kagami::editor
