// SPDX-License-Identifier: Apache-2.0
#include "config.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <string_view>
#include <utility>

namespace kagami::player {
namespace {

[[nodiscard]] std::optional<runtime::ActionKind> parseKind(std::string_view kind) {
    if (kind.empty() || kind == "button") {
        return runtime::ActionKind::Button;
    }
    if (kind == "axis") {
        return runtime::ActionKind::Axis;
    }
    if (kind == "stick") {
        return runtime::ActionKind::Stick;
    }
    return std::nullopt;
}

} // namespace

Result<runtime::ActionMap> buildActionMap(const exporter::GameDescription& game) {
    std::vector<runtime::ActionDesc> actions;
    actions.reserve(game.actions.size());
    for (const exporter::ActionSpec& spec : game.actions) {
        const auto kind = parseKind(spec.kind);
        if (!kind) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("action '{}': unknown kind '{}'", spec.name, spec.kind));
        }
        std::vector<runtime::Binding> bindings;
        bindings.reserve(spec.bindings.size());
        for (const std::string& text : spec.bindings) {
            auto parsed = runtime::parseBinding(text);
            if (!parsed) {
                return makeError(ErrorCode::InvalidArgument,
                                 std::format("action '{}': {}", spec.name, parsed.error().message));
            }
            bindings.push_back(*parsed);
        }
        actions.push_back(
            runtime::ActionDesc{.name = spec.name, .kind = *kind, .bindings = std::move(bindings)});
    }
    return runtime::ActionMap::create(std::move(actions));
}

Result<Guid> startScene(const exporter::GameDescription& game, const runtime::Manifest& manifest,
                        const std::optional<std::string>& selected) {
    std::string_view name = game.start;
    if (selected) {
        name = *selected;
        if (name.empty() || !std::ranges::contains(game.roots, name)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("the game has no selectable level \"{}\"", name));
        }
    } else if (name.empty() && !game.roots.empty()) {
        name = game.roots.front();
    }
    const auto* entry = manifest.findByName(name);
    if (entry == nullptr || entry->type != runtime::cooked::AssetType::Scene) {
        return makeError(ErrorCode::NotFound, std::format("the assets have no scene \"{}\"", name));
    }
    return entry->guid;
}

std::vector<ControlSlot> deriveControls(const runtime::ActionMap& map) {
    std::vector<ControlSlot> slots;
    for (const runtime::ActionDesc& action : map.actions()) {
        switch (action.kind) {
        case runtime::ActionKind::Button:
            slots.push_back(ControlSlot{.action = action.name,
                                        .keyUiId = "key." + action.name,
                                        .padUiId = "pad." + action.name,
                                        .kind = runtime::ActionKind::Button,
                                        .part = 0});
            break;
        case runtime::ActionKind::Axis:
            slots.push_back(ControlSlot{.action = action.name,
                                        .keyUiId = "key." + action.name + "_left",
                                        .padUiId = {},
                                        .kind = runtime::ActionKind::Axis,
                                        .part = 0});
            slots.push_back(ControlSlot{.action = action.name,
                                        .keyUiId = "key." + action.name + "_right",
                                        .padUiId = {},
                                        .kind = runtime::ActionKind::Axis,
                                        .part = 1});
            break;
        case runtime::ActionKind::Stick: {
            static constexpr std::array<std::string_view, 4> kMoveNames{"forward", "back", "left",
                                                                        "right"};
            static constexpr std::array<std::string_view, 4> kStickSuffixes{"_up", "_down", "_left",
                                                                            "_right"};
            for (std::uint8_t part = 0; part < 4; ++part) {
                std::string keyId =
                    action.name == "move"
                        ? std::format("key.{}", kMoveNames.at(part))
                        : std::format("key.{}{}", action.name, kStickSuffixes.at(part));
                slots.push_back(ControlSlot{.action = action.name,
                                            .keyUiId = std::move(keyId),
                                            .padUiId = {},
                                            .kind = runtime::ActionKind::Stick,
                                            .part = part});
            }
            break;
        }
        }
    }
    return slots;
}

} // namespace kagami::player
