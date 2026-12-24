// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>
#include <kagami/runtime/ui_values.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {

struct UiDocumentNode {
    render_2d::UiNodeDesc desc;
    std::string textKey;
    std::string font; ///< A face of the font set, tried before the chain of the locale.
    std::array<std::string, 4> neighbors;
    std::vector<UiDocumentNode> children;
};

enum class UiBindingProperty : std::uint8_t {
    Text,  ///< A string, or a number as short as it reads back.
    Value, ///< Of a toggle or slider.
    Shown, ///< Unless the value is 0. Not of the root.
};

struct UiBinding {
    std::string node;
    UiBindingProperty property{};
    UiBindingSource source{};
    /// Component.field for ECS, a ScriptState slot from 1 to 8 for Luau, any name for App.
    std::string key;
    std::string entity; ///< Entity name used by the ECS resolver. Empty for App.
};

enum class UiDispatchKind : std::uint8_t { Action, Script, App };

struct UiDispatch {
    std::string node;
    render_2d::UiEventKind event{};
    UiDispatchKind kind{};
    std::string target;
};

using UiStringTable = std::map<std::string, std::string, std::less<>>;

struct UiDocument {
    UiDocumentNode root;
    std::string defaultLocale;
    std::map<std::string, UiStringTable, std::less<>> locales;
    std::vector<UiBinding> bindings;
    std::vector<UiDispatch> dispatch;
};

/// Validates the entire document and its internal references without mutating a live UI tree.
[[nodiscard]] Result<UiDocument> parseUiDocument(std::string_view source);

} // namespace kagami::runtime
