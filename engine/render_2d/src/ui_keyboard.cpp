// SPDX-License-Identifier: Apache-2.0
// Keys and the gamepad: focus, text editing and shortcuts.
#include "ui_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <span>
#include <utility>

namespace kagami::render_2d {
namespace {

std::optional<UiNav> arrow(platform::KeyCode key) {
    if (key == platform::KeyCode::Left) {
        return UiNav::Left;
    }
    if (key == platform::KeyCode::Right) {
        return UiNav::Right;
    }
    if (key == platform::KeyCode::Up) {
        return UiNav::Up;
    }
    return key == platform::KeyCode::Down ? std::optional(UiNav::Down) : std::nullopt;
}

std::optional<UiKey> listKey(platform::KeyCode key) {
    using platform::KeyCode;
    constexpr std::array kKeys{
        std::pair{KeyCode::Left, UiKey::Left},     std::pair{KeyCode::Right, UiKey::Right},
        std::pair{KeyCode::Up, UiKey::Up},         std::pair{KeyCode::Down, UiKey::Down},
        std::pair{KeyCode::PageUp, UiKey::PageUp}, std::pair{KeyCode::PageDown, UiKey::PageDown},
        std::pair{KeyCode::Home, UiKey::Home},     std::pair{KeyCode::End, UiKey::End}};
    for (const auto& [code, value] : kKeys) {
        if (code == key) {
            return value;
        }
    }
    return std::nullopt;
}

/// The key by its label, which tests may leave out.
platform::KeyCode labelled(const platform::KeyEvent& data) {
    return data.label != platform::KeyCode::Unknown ? data.label : data.key;
}

} // namespace

void UiTree::Impl::focusables(UiNodeId id, std::vector<UiNodeId>& candidates) const {
    std::vector pending{id};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        const auto* node = nodes.get(current);
        if (node == nullptr || !node->desc.enabled) {
            continue;
        }
        const auto visible = intersectUiRects(node->pixels, node->clip);
        if ((uiFocusable(node->desc.kind) || node->desc.keys) && focusHolder(current) == current &&
            visible.width > 0.0F && visible.height > 0.0F) {
            candidates.push_back(current);
        }
        pending.insert(pending.end(), node->laidOut.rbegin(), node->laidOut.rend());
    }
}

bool UiTree::Impl::tab(bool backwards) {
    ring = true;
    std::vector<UiNodeId> candidates;
    focusables(modalPopup() != nullptr ? modalPopup()->id : root, candidates);
    if (candidates.empty()) {
        return false;
    }
    const auto position = std::ranges::find(candidates, focus);
    if (backwards) {
        setFocus(position == candidates.begin() || position == candidates.end()
                     ? candidates.back()
                     : *std::prev(position));
    } else {
        setFocus(position == candidates.end() || std::next(position) == candidates.end()
                     ? candidates.front()
                     : *std::next(position));
    }
    return true;
}

bool UiTree::Impl::navigate(UiNav direction) {
    ring = true;
    auto* from = nodes.get(focus);
    if (from == nullptr) {
        return tab(false);
    }
    if (from->desc.keys) { // Of a gamepad.
        constexpr std::array kKeys{UiKey::Left, UiKey::Right, UiKey::Up, UiKey::Down};
        emit(UiEventKind::Key, *from, kKeys[static_cast<std::size_t>(direction)]);
        return true;
    }
    const bool horizontal = direction == UiNav::Left || direction == UiNav::Right;
    if (from->desc.kind == UiKind::Slider && horizontal) {
        step(*from, direction);
        return true;
    }
    std::vector<UiNodeId> candidates;
    focusables(modalPopup() != nullptr ? modalPopup()->id : root, candidates);
    const auto explicitNext = from->neighbors[static_cast<std::size_t>(direction)];
    if (std::ranges::find(candidates, explicitNext) != candidates.end()) {
        setFocus(explicitNext);
        return true;
    }
    const bool negative = direction == UiNav::Left || direction == UiNav::Up;
    UiNodeId nearest;
    float best = std::numeric_limits<float>::infinity();
    for (const auto id : candidates) {
        if (id == focus) {
            continue;
        }
        const auto to = nodes.get(id)->pixels;
        const auto a = from->pixels;
        const float dx = (to.x + (to.width * 0.5F)) - (a.x + (a.width * 0.5F));
        const float dy = (to.y + (to.height * 0.5F)) - (a.y + (a.height * 0.5F));
        const float primary = (negative ? -1.0F : 1.0F) * (horizontal ? dx : dy);
        const float cross = horizontal ? dy : dx;
        // Weight cross-axis displacement so slightly further aligned nodes win.
        const float score = (primary * primary) + (4.0F * cross * cross);
        if (primary > 0.0F && score < best) {
            best = score;
            nearest = id;
        }
    }
    if (nearest.isValid()) {
        setFocus(nearest);
    }
    return true;
}

void UiTree::Impl::step(UiNodeRecord& slider, UiNav direction) {
    constexpr float kStep = 0.05F;
    const float value =
        std::clamp(slider.desc.value + (direction == UiNav::Left ? -kStep : kStep), 0.0F, 1.0F);
    if (slider.desc.value != value) {
        slider.desc.value = value;
        emit(UiEventKind::ValueChanged, slider, value);
    }
}

UiModifiers UiTree::Impl::modifiers() const {
    // Windows reports AltGr as Control and the right Alt.
    return {.control = (held.leftControl || held.rightControl) && !held.rightAlt,
            .shift = held.leftShift || held.rightShift,
            .alt = held.leftAlt && !held.rightAlt};
}

UiModifiers UiTree::modifiers() const {
    return impl_->modifiers();
}

bool UiTree::Impl::modifier(platform::KeyCode key, bool pressed) {
    using platform::KeyCode;
    const std::array keys{std::pair{KeyCode::LeftShift, &held.leftShift},
                          std::pair{KeyCode::RightShift, &held.rightShift},
                          std::pair{KeyCode::LeftControl, &held.leftControl},
                          std::pair{KeyCode::RightControl, &held.rightControl},
                          std::pair{KeyCode::LeftAlt, &held.leftAlt},
                          std::pair{KeyCode::RightAlt, &held.rightAlt}};
    const std::span all(keys); // Iterators of an array are pointers in some libraries only.
    const auto found = std::ranges::find(all, key, &std::pair<KeyCode, bool*>::first);
    if (found == all.end()) {
        return false;
    }
    *found->second = pressed;
    return true;
}

bool UiTree::Impl::escape() {
    const auto* carrying = dragging ? nodes.get(capture) : nullptr;
    if (carrying != nullptr && !carrying->desc.carries.empty()) {
        endDrag();
        return true;
    }
    const Popup* top = modalPopup();
    if (top != nullptr) {
        closePopups(static_cast<std::size_t>(top - popups.data()));
    }
    return top != nullptr;
}

bool UiTree::Impl::key(const platform::KeyEvent& data) {
    using platform::KeyCode;
    auto* node = nodes.get(focus);
    if (modifier(data.key, data.pressed)) {
        const bool shift = data.key == KeyCode::LeftShift || data.key == KeyCode::RightShift;
        return shift && node != nullptr && node->field.has_value();
    }
    const UiModifiers with = modifiers();
    if (data.key == KeyCode::Tab && !with.control && !with.alt) {
        return !data.pressed ? focus.isValid() : tab(with.shift) || modalPopup() != nullptr;
    }
    if (data.pressed && data.key == KeyCode::Escape && escape()) {
        return true;
    }
    if (node != nullptr ? nodeKey(*node, data) : firstKey(data)) {
        return true;
    }
    if (!data.pressed) {
        return false;
    }
    if (modalPopup() != nullptr) {
        return true;
    }
    const Shortcut* shortcut = findShortcut(data);
    if (shortcut != nullptr) {
        events.push_back({.kind = UiEventKind::Shortcut, .id = shortcut->id, .value = {}});
    }
    return shortcut != nullptr;
}

bool UiTree::Impl::firstKey(const platform::KeyEvent& data) {
    return data.pressed && modalPopup() != nullptr && arrow(data.key) && tab(false);
}

bool UiTree::Impl::nodeKey(UiNodeRecord& node, const platform::KeyEvent& data) {
    using platform::KeyCode;
    if (node.field) {
        return fieldKey(node, *node.field, data);
    }
    const UiModifiers with = modifiers();
    if (with.control || with.alt) {
        return false; // For a shortcut.
    }
    if (const auto key = node.desc.keys ? listKey(data.key) : std::nullopt) {
        if (data.pressed) {
            ring = true;
            emit(UiEventKind::Key, node, *key);
        }
        return true;
    }
    if ((node.desc.kind == UiKind::Button || node.desc.kind == UiKind::Toggle || node.desc.keys) &&
        (data.key == KeyCode::Enter || data.key == KeyCode::Space)) {
        return !data.pressed || activate(focus);
    }
    if (const auto direction = arrow(data.key)) {
        return !data.pressed || navigate(*direction);
    }
    return false;
}

bool UiTree::Impl::keyRepeat(const platform::KeyRepeatEvent& data) {
    using platform::KeyCode;
    const auto* node = nodes.get(focus);
    if (node == nullptr || data.key == KeyCode::Tab || data.key == KeyCode::Enter ||
        data.key == KeyCode::Escape) {
        return false;
    }
    const bool moves = node->desc.kind == UiKind::Slider || (node->desc.keys && listKey(data.key));
    return (node->field || moves) &&
           nodeKey(*nodes.get(focus), {.key = data.key, .pressed = true, .label = data.label});
}

const UiTree::Impl::Shortcut* UiTree::Impl::findShortcut(const platform::KeyEvent& data) const {
    const auto found = std::ranges::find_if(shortcuts, [&](const Shortcut& shortcut) {
        return shortcut.key == labelled(data) && shortcut.modifiers == modifiers();
    });
    return found == shortcuts.end() ? nullptr : &*found;
}

void UiTree::addShortcut(platform::KeyCode key, UiModifiers modifiers, std::string id) {
    impl_->shortcuts.push_back({.key = key, .modifiers = modifiers, .id = std::move(id)});
}

bool UiTree::Impl::fieldKey(UiNodeRecord& node, UiTextField& field,
                            const platform::KeyEvent& data) {
    using platform::KeyCode;
    if (data.key == KeyCode::Enter) {
        return !data.pressed || !field.preedit().utf8.empty() || activate(focus);
    }
    // Typing must not reach gameplay; the keys below never type.
    if (data.key == KeyCode::Escape || (data.key >= KeyCode::F1 && data.key <= KeyCode::F12)) {
        return false;
    }
    const UiModifiers with = modifiers();
    const auto listed = node.desc.keys && !with.control && !with.alt && !with.shift
                            ? listKey(data.key)
                            : std::nullopt;
    if (listed == UiKey::Up || listed == UiKey::Down || listed == UiKey::PageUp ||
        listed == UiKey::PageDown) {
        if (data.pressed) {
            emit(UiEventKind::Key, node, *listed);
        }
        return true;
    }
    if (!data.pressed) {
        return true;
    }
    if (!node.paragraph) {
        refreshText(node);
    }
    const TextLayout empty;
    const auto& text = node.paragraph ? *node.paragraph : empty;
    if ((with.control && fieldShortcut(field, labelled(data), text)) ||
        field.key(data.key, text, with.shift)) {
        fieldEdited(node, field);
        return true;
    }
    return !(with.control || with.alt) || findShortcut(data) == nullptr;
}

bool UiTree::Impl::fieldShortcut(UiTextField& field, platform::KeyCode key,
                                 const TextLayout& text) {
    using platform::KeyCode;
    if (key == KeyCode::A) {
        field.selectAll();
    } else if (key == KeyCode::C || key == KeyCode::X) {
        if (std::string selected = field.selectedText(); !selected.empty()) {
            copied = std::move(selected);
            if (key == KeyCode::X) {
                field.key(KeyCode::Delete, text);
            }
        }
    } else if (key == KeyCode::V) {
        pasteRequested = true;
        pasting = true;
    } else if (key == KeyCode::Y || (key == KeyCode::Z && modifiers().shift)) {
        field.redo();
    } else if (key == KeyCode::Z) {
        field.undo();
    } else {
        return false;
    }
    return true;
}

void UiTree::Impl::fieldEdited(UiNodeRecord& node, const UiTextField& field) {
    if (node.desc.text != field.text()) {
        node.desc.text = field.text();
        emit(UiEventKind::ValueChanged, node, node.desc.text);
    }
    // The preedit and the caret show even when the committed text is the same.
    node.shapedScale = 0.0;
    dirty(focus);
    refreshText(node);
    textStateDirty = true;
}

bool UiTree::gamepad(platform::GamepadButton button) {
    using platform::GamepadButton;
    switch (button) {
    case GamepadButton::DpadLeft:
        return impl_->navigate(UiNav::Left);
    case GamepadButton::DpadRight:
        return impl_->navigate(UiNav::Right);
    case GamepadButton::DpadUp:
        return impl_->navigate(UiNav::Up);
    case GamepadButton::DpadDown:
        return impl_->navigate(UiNav::Down);
    case GamepadButton::South:
        return impl_->activate(impl_->focus);
    case GamepadButton::East:
        return impl_->escape();
    case GamepadButton::West:
    case GamepadButton::North:
    case GamepadButton::Back:
    case GamepadButton::Guide:
    case GamepadButton::Start:
    case GamepadButton::LeftStick:
    case GamepadButton::RightStick:
    case GamepadButton::LeftShoulder:
    case GamepadButton::RightShoulder:
    case GamepadButton::Misc1:
    case GamepadButton::RightPaddle1:
    case GamepadButton::LeftPaddle1:
    case GamepadButton::RightPaddle2:
    case GamepadButton::LeftPaddle2:
    case GamepadButton::Touchpad:
    case GamepadButton::Count:
        return false;
    }
    std::unreachable();
}

} // namespace kagami::render_2d
