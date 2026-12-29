// SPDX-License-Identifier: Apache-2.0
#include "texture_format.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/ktx2.hpp>
#include <kagami/runtime/ui_runtime.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <format>
#include <iterator>
#include <type_traits>
#include <utility>

namespace kagami::runtime {
namespace {

using namespace render_2d;

struct NodeRef {
    const UiDocumentNode* node;
    std::size_t parent; ///< Index in level order. The root's parent is unused.
    std::string path;
};

std::vector<NodeRef> flatten(const UiDocumentNode& root) {
    std::vector<NodeRef> nodes{{&root, 0, "$.root"}};
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto* node = nodes[i].node;
        for (std::size_t j = 0; j < node->children.size(); ++j) {
            auto path = std::format("{}.children[{}]", nodes[i].path, j);
            nodes.push_back({&node->children[j], i, std::move(path)});
        }
    }
    return nodes;
}

/// The description of a node with its font.
Result<UiNodeDesc> describe(const NodeRef& ref, const UiFonts& fonts) {
    UiNodeDesc desc = ref.node->desc;
    if (!ref.node->font.empty()) {
        desc.font = fonts.face(ref.node->font);
        if (!desc.font) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("{}.font: the font set has no face '{}'", ref.path, ref.node->font));
        }
    }
    return desc;
}

const std::string* lookup(const std::map<std::string, UiStringTable, std::less<>>& locales,
                          std::string_view locale, std::string_view key) {
    const auto table = locales.find(locale);
    if (table == locales.end()) {
        return nullptr;
    }
    const auto entry = table->second.find(key);
    return entry == table->second.end() ? nullptr : &entry->second;
}

std::optional<float> asNumber(const UiValue& value) {
    if (const auto* flag = std::get_if<bool>(&value)) {
        return *flag ? 1.0F : 0.0F;
    }
    const auto* number = std::get_if<float>(&value);
    return number == nullptr ? std::nullopt : std::optional(*number);
}

/// Of a ValueChanged event, which has a value that can be bound.
UiValue bindable(const render_2d::UiValue& value) {
    return std::visit(
        [](const auto& held) -> UiValue {
            if constexpr (std::is_constructible_v<UiValue, decltype(held)>) {
                return held;
            } else {
                return {};
            }
        },
        value);
}

void pulse(ActionState& state, ActionSlot slot) {
    const std::uint64_t bit = std::uint64_t{1} << slot.index;
    state.pressed |= bit;
    state.released |= bit & ~state.held;
}

} // namespace

UiRuntime::UiRuntime(UiDocument document, const UiFonts& fonts, render_2d::UiTree tree)
    : fonts_(&fonts), defaultLocale_(std::move(document.defaultLocale)),
      locales_(std::move(document.locales)), bindings_(std::move(document.bindings)),
      dispatch_(std::move(document.dispatch)), tree_(std::move(tree)) {}

Result<UiRuntime> UiRuntime::load(std::string_view json, const UiFonts& fonts,
                                  const ActionMap& actions) {
    auto document = parseUiDocument(json);
    if (!document) {
        return std::unexpected(document.error());
    }
    for (std::size_t i = 0; i < document->dispatch.size(); ++i) {
        const auto& item = document->dispatch[i];
        if (item.kind == UiDispatchKind::Action) {
            const auto action = actions.find(item.target);
            if (!action || actions.slot(*action).kind != ActionKind::Button) {
                return makeError(ErrorCode::InvalidArgument,
                                 std::format("$.dispatch[{}].action: unknown button action '{}'", i,
                                             item.target));
            }
        }
    }
    const auto nodes = flatten(document->root);
    render_2d::UiTree tree(fonts.library(), {}, static_cast<std::uint32_t>(nodes.size()));
    std::vector<render_2d::UiNodeId> ids;
    ids.reserve(nodes.size());
    for (const auto& ref : nodes) {
        auto desc = describe(ref, fonts);
        if (!desc) {
            return std::unexpected(desc.error());
        }
        const auto id =
            tree.add(ids.empty() ? render_2d::UiNodeId{} : ids[ref.parent], std::move(*desc));
        if (!id) {
            return makeError(id.error().code, std::format("{}: {}", ref.path, id.error().message));
        }
        ids.push_back(*id);
    }

    std::vector<std::pair<render_2d::UiNodeId, std::string>> localized;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto& node = *nodes[i].node;
        if (!node.textKey.empty()) {
            localized.emplace_back(ids[i], node.textKey);
        }
        for (std::size_t j = 0; j < node.neighbors.size(); ++j) {
            if (!node.neighbors.at(j).empty()) {
                tree.setNeighbor(ids[i], static_cast<render_2d::UiNav>(j),
                                 tree.find(node.neighbors.at(j)));
            }
        }
    }
    UiRuntime ui(std::move(*document), fonts, std::move(tree));
    ui.localized_ = std::move(localized);
    ui.setLocale(ui.defaultLocale_);
    return ui;
}

void UiRuntime::setLocale(std::string_view locale) {
    // The strings of "zh" serve "zh-CN" when the document has none of its own.
    const std::string_view language = locale.substr(0, locale.find_first_of("-_"));
    if (!locales_.contains(locale) && locales_.contains(language)) {
        locale = language;
    }
    locale_ = locale;
    tree_.setFallback(fonts_->chain(locale));
    for (const auto& [id, key] : localized_) {
        const auto* text = lookup(locales_, locale, key);
        if (text == nullptr) {
            text = lookup(locales_, defaultLocale_, key);
            if (missingKeys_.emplace(locale, key).second) {
                logWarn("UI locale '{}': missing string '{}'", locale, key);
            }
        }
        tree_.setText(id, text == nullptr ? key : *text);
    }
}

std::string UiRuntime::text(std::string_view key) const {
    const auto* text = lookup(locales_, locale_, key);
    if (text == nullptr) {
        text = lookup(locales_, defaultLocale_, key);
    }
    return text == nullptr ? std::string(key) : *text;
}

void UiRuntime::loadImages(const AssetLibrary& assets, render_2d::QuadBatcher& batcher) const {
    for (const render_2d::UiNodeId id : tree_.nodes()) {
        const std::string& name = tree_.describe(id)->image;
        if (name.empty() || batcher.images().find(name) != nullptr) {
            continue;
        }
        const auto loaded =
            assets.read(parseGuid(name).value_or(Guid{}), cooked::AssetType::Texture)
                .and_then([](const auto& bytes) { return readKtx2(bytes); })
                .and_then([&](const Ktx2Image& image) {
                    return batcher.images().add(name, {.width = image.width,
                                                       .height = image.height,
                                                       .format = formatOf(image.format),
                                                       .mips = image.levels});
                });
        if (!loaded) {
            logError("UI image of '{}': {}", tree_.describe(id)->id, loaded.error().message);
        }
    }
}

Result<void> UiRuntime::syncBindings(const World& world) {
    // One missing or mismatched binding must not freeze the rest of the HUD; report the first
    // failure after updating the remaining bindings.
    Result<void> first;
    const auto keep = [&first](Error error) {
        if (first) {
            first = std::unexpected(std::move(error));
        }
    };
    for (const auto& binding : bindings_) {
        const auto value = binding.source == UiBindingSource::App
                               ? Result<UiValue>(app_.read ? app_.read(binding.key) : UiValue{})
                               : world.readUiValue(binding.source, binding.entity, binding.key);
        if (!value) {
            keep(value.error());
            continue;
        }
        const auto id = tree_.find(binding.node);
        const auto* text = std::get_if<std::string>(&*value);
        const std::optional<float> number = asNumber(*value);
        if (text != nullptr && binding.property == UiBindingProperty::Text) {
            tree_.setText(id, *text);
            continue;
        }
        if (!number) {
            keep(Error{.code = ErrorCode::InvalidArgument,
                       .message = std::format("UI binding '{}': value type does not fit node '{}'",
                                              binding.key, binding.node)});
            continue;
        }
        switch (binding.property) {
        case UiBindingProperty::Text:
            tree_.setText(id, std::format("{}", *number));
            break;
        case UiBindingProperty::Value:
            tree_.setValue(id, *number);
            break;
        case UiBindingProperty::Shown:
            tree_.setShown(id, *number != 0.0F);
            break;
        }
    }
    return first;
}

std::optional<platform::TextInputState> UiRuntime::takeTextInputState() {
    return tree_.takeTextInputState();
}

const UiBinding* UiRuntime::written(const render_2d::UiEvent& event) const {
    if (event.kind != render_2d::UiEventKind::ValueChanged) {
        return nullptr;
    }
    const auto property = std::holds_alternative<std::string>(event.value)
                              ? UiBindingProperty::Text
                              : UiBindingProperty::Value;
    const auto binding = std::ranges::find_if(bindings_, [&](const UiBinding& candidate) {
        return candidate.node == event.id && candidate.property == property;
    });
    return binding == bindings_.end() ? nullptr : &*binding;
}

bool UiRuntime::dispatchToApp(const render_2d::UiEvent& event) const {
    const UiBinding* binding = written(event);
    bool world = binding != nullptr && binding->source != UiBindingSource::App;
    if (binding != nullptr && !world && app_.write) {
        app_.write(binding->key, bindable(event.value));
    }
    for (const UiDispatch& dispatch : dispatch_) {
        if (dispatch.node != event.id || dispatch.event != event.kind) {
            continue;
        }
        if (dispatch.kind != UiDispatchKind::App) {
            world = true;
        } else if (app_.call) {
            app_.call(dispatch.target);
        }
    }
    return world;
}

void UiRuntime::collect(std::uint64_t timestampNs) {
    for (auto& event : tree_.takeEvents()) {
        if (dispatchToApp(event)) {
            pending_.push_back({timestampNs, std::move(event)});
        }
    }
}

bool UiRuntime::push(ActionMapper& mapper, const platform::WindowEvent& event) {
    if (mapper.capture(event)) {
        return true;
    }
    bool consumed = tree_.route(event.payload);
    if (const auto* key = std::get_if<platform::KeyEvent>(&event.payload)) {
        if (!key->pressed) {
            consumed = consumedKeys_.erase(key->key) != 0;
        } else if (consumed) {
            consumedKeys_.insert(key->key);
        } else {
            consumedKeys_.erase(key->key);
        }
    }
    collect(event.timestampNs);
    if (!consumed) {
        mapper.push(event);
    }
    return consumed;
}

bool UiRuntime::push(ActionMapper& mapper, const platform::GamepadEvent& event) {
    if (mapper.capture(event)) {
        return true;
    }
    bool consumed = false;
    if (const auto* button = std::get_if<platform::GamepadButtonEvent>(&event.payload)) {
        const auto key = std::pair(button->id, button->button);
        if (button->pressed) {
            consumed = tree_.gamepad(button->button);
            if (consumed) {
                consumedPadButtons_.insert(key);
            }
        } else {
            consumed = consumedPadButtons_.erase(key) != 0;
        }
    } else if (const auto* disconnected =
                   std::get_if<platform::GamepadDisconnectedEvent>(&event.payload)) {
        std::erase_if(consumedPadButtons_,
                      [&](const auto& key) { return key.first == disconnected->id; });
    }
    collect(event.timestampNs);
    if (!consumed) {
        mapper.push(event);
    }
    return consumed;
}

Result<void> UiRuntime::activate(std::string_view id) {
    if (auto activated = tree_.activate(tree_.find(id)); !activated) {
        return activated;
    }
    std::uint64_t last = 0;
    for (const auto& input : pending_) {
        last = std::max(last, input.timestampNs);
    }
    collect(last);
    return {};
}

Result<void> UiRuntime::writeBinding(World& world, const render_2d::UiEvent& event) const {
    const UiBinding* binding = written(event);
    if (binding == nullptr || binding->source == UiBindingSource::App) {
        return {};
    }
    return world.writeUiValue(binding->source, binding->entity, binding->key,
                              bindable(event.value));
}

Result<void> UiRuntime::dispatchEvent(World& world, const ActionMap& map,
                                      const render_2d::UiEvent& event, ActionState& actions) const {
    Result<void> first;
    for (const auto& dispatch : dispatch_) {
        if (dispatch.node != event.id || dispatch.event != event.kind) {
            continue;
        }
        switch (dispatch.kind) {
        case UiDispatchKind::Script:
            if (auto result = world.callUiScript(dispatch.target); !result && first) {
                first = std::move(result);
            }
            break;
        case UiDispatchKind::Action: {
            const auto action = map.find(dispatch.target);
            KAGAMI_ASSERT(action.has_value(), "applyInput uses the action map load() validated");
            pulse(actions, map.slot(*action));
            break;
        }
        case UiDispatchKind::App:
            break; // Called when the event came.
        }
    }
    return first;
}

Result<void> UiRuntime::applyInput(World& world, ActionMapper& mapper, std::uint64_t tickEndNs) {
    auto state = mapper.sample(tickEndNs);
    std::ranges::stable_sort(pending_, {}, &Pending::timestampNs);
    const auto end = std::ranges::lower_bound(pending_, tickEndNs, {}, &Pending::timestampNs);
    const std::vector<Pending> due(std::make_move_iterator(pending_.begin()),
                                   std::make_move_iterator(end));
    pending_.erase(pending_.begin(), end);
    // A failing UI command (read-only field, Luau error) must not drop the other due events or
    // the sampled gameplay action edges; report the first failure after applying the rest.
    Result<void> first;
    const auto keep = [&first](Result<void> result) {
        if (!result && first) {
            first = std::move(result);
        }
    };
    for (const auto& input : due) {
        keep(writeBinding(world, input.event));
        keep(dispatchEvent(world, mapper.map(), input.event, state));
    }
    if (state != world.actions()) {
        keep(world.apply(SetActionState{state}).transform([](const CommandResult&) {}));
    }
    return first;
}

} // namespace kagami::runtime
