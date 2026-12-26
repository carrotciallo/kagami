// SPDX-License-Identifier: Apache-2.0
#include "ui_internal.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <optional>
#include <utility>

namespace kagami::render_2d {

bool uiContains(UiRect rect, float x, float y) {
    return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

bool uiFocusable(UiKind kind) {
    return kind == UiKind::Button || kind == UiKind::Toggle || kind == UiKind::Slider ||
           kind == UiKind::TextField;
}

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

} // namespace

void UiTree::Impl::emit(UiEventKind kind, const UiNodeRecord& node, UiValue value) {
    events.push_back(UiEvent{kind, node.desc.id, std::move(value)});
}

void UiTree::Impl::setFocus(UiNodeId id) {
    if (id == focus) {
        return;
    }
    pasting = false;
    if (auto* old = nodes.get(focus)) {
        if (old->field) {
            old->field->clearPreedit();
            old->shapedScale = 0.0;
            refreshText(*old);
            dirty(focus);
            textStateDirty = true;
        }
        emit(UiEventKind::FocusChanged, *old, false);
    }
    focus = id;
    if (const auto* next = nodes.get(focus)) {
        textStateDirty = textStateDirty || next->field.has_value();
        emit(UiEventKind::FocusChanged, *next, true);
    }
}

UiNodeId UiTree::Impl::hit(UiNodeId id, float x, float y) const {
    struct Visit {
        UiNodeId id;
        bool childrenVisited = false;
    };
    std::vector pending{Visit{id}};
    while (!pending.empty()) {
        const auto entry = pending.back();
        pending.pop_back();
        const auto* node = nodes.get(entry.id);
        if (node == nullptr || !uiContains(node->clip, x, y)) {
            continue;
        }
        if (entry.childrenVisited) {
            if (uiContains(node->pixels, x, y)) {
                return entry.id;
            }
            continue;
        }
        pending.push_back(Visit{entry.id, true});
        for (const auto child : node->laidOut) {
            pending.push_back(Visit{child});
        }
    }
    return {};
}

UiNodeId UiTree::hitTest(float x, float y) const {
    return impl_->hit(impl_->root, x, y);
}

UiNodeId UiTree::Impl::interactive(UiNodeId id) const {
    const auto* node = nodes.get(id);
    while (node != nullptr && !uiFocusable(node->desc.kind)) {
        id = node->parent;
        node = nodes.get(id);
    }
    return node == nullptr ? UiNodeId{} : id;
}

void UiTree::Impl::focusables(UiNodeId id, std::vector<UiNodeId>& candidates) const {
    std::vector pending{id};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        const auto* node = nodes.get(current);
        if (node == nullptr) {
            continue;
        }
        const auto visible = intersectUiRects(node->pixels, node->clip);
        if (uiFocusable(node->desc.kind) && visible.width > 0.0F && visible.height > 0.0F) {
            candidates.push_back(current);
        }
        pending.insert(pending.end(), node->laidOut.rbegin(), node->laidOut.rend());
    }
}

bool UiTree::Impl::tab(bool backwards) {
    ring = true;
    std::vector<UiNodeId> candidates;
    focusables(root, candidates);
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
    const bool horizontal = direction == UiNav::Left || direction == UiNav::Right;
    if (from->desc.kind == UiKind::Slider && horizontal) {
        step(*from, direction);
        return true;
    }
    std::vector<UiNodeId> candidates;
    focusables(root, candidates);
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

bool UiTree::Impl::activate(UiNodeId id) {
    auto* node = nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    switch (node->desc.kind) {
    case UiKind::Button:
        emit(UiEventKind::Activate, *node);
        return true;
    case UiKind::Toggle: {
        const bool on = node->desc.value == 0.0F;
        node->desc.value = static_cast<float>(on);
        animate(id);
        emit(UiEventKind::ValueChanged, *node, on);
        return true;
    }
    case UiKind::TextField:
        emit(UiEventKind::Submit, *node, node->desc.text);
        return true;
    case UiKind::Box:
    case UiKind::Text:
    case UiKind::Image:
    case UiKind::Slider:
    case UiKind::List:
    case UiKind::Scroll:
        return false;
    }
    std::unreachable();
}

void UiTree::Impl::slide(UiNodeRecord& node) {
    const auto box = node.pixels;
    if (box.width > 0.0F) {
        const float value = std::clamp((mouseX - box.x) / box.width, 0.0F, 1.0F);
        if (value != node.desc.value) {
            node.desc.value = value;
            emit(UiEventKind::ValueChanged, node, value);
        }
    }
}

void UiTree::Impl::drag(const UiNodeRecord& node) {
    constexpr float kStart = 3.0F; // A click may move a little.
    const float moved = (mouseX - dragX) / static_cast<float>(viewport.scale);
    if (!dragging && std::abs(moved) < kStart) {
        return;
    }
    dragging = true;
    if (moved != 0.0F) {
        dragX = mouseX;
        emit(UiEventKind::Drag, node, moved);
    }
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

bool UiTree::Impl::button(const platform::MouseButtonEvent& data) {
    if (data.button != platform::MouseButton::Left) {
        return false;
    }
    const auto id = interactive(hit(root, mouseX, mouseY));
    auto* node = nodes.get(id);
    if (!data.pressed) {
        const auto previous = std::exchange(capture, {});
        if (std::exchange(dragging, false)) {
            if (const auto* dragged = nodes.get(previous)) {
                emit(UiEventKind::DragEnd, *dragged);
            }
        } else if (previous == id && node != nullptr && !node->field) {
            activate(previous);
        }
        return previous.isValid();
    }
    if (node == nullptr) {
        setFocus({});
        return false;
    }
    capture = id;
    dragX = mouseX;
    setFocus(id);
    ring = pointerRing;
    if (node->desc.kind == UiKind::Slider) {
        slide(*node);
    } else if (node->field && node->paragraph) {
        const Origin origin = textOrigin(*node);
        node->field->placeCaret(*node->paragraph, mouseX - origin.x, mouseY - origin.y,
                                leftShift || rightShift);
        revealCaret(*node);
        textStateDirty = true;
    }
    return true;
}

bool UiTree::Impl::pointer(const platform::MouseMoveEvent& data) {
    mouseX = static_cast<float>(data.x);
    mouseY = static_cast<float>(data.y);
    hover = hit(root, mouseX, mouseY);
    auto* node = nodes.get(capture);
    if (node == nullptr) {
        return false;
    }
    if (node->desc.kind == UiKind::Slider) {
        slide(*node);
    } else if (node->desc.draggable) {
        drag(*node);
    } else if (node->field && node->paragraph) {
        const Origin origin = textOrigin(*node);
        node->field->placeCaret(*node->paragraph, mouseX - origin.x, mouseY - origin.y, true);
        revealCaret(*node);
        textStateDirty = true;
    }
    return true;
}

bool UiTree::Impl::wheel(const platform::ScrollEvent& data) {
    auto id = hit(root, mouseX, mouseY);
    while (auto* node = nodes.get(id)) {
        if (node->desc.kind == UiKind::Scroll || node->desc.kind == UiKind::List) {
            constexpr float kWheelStep = 32.0F;
            const float next =
                std::clamp(node->scroll - (static_cast<float>(data.dy) * kWheelStep), 0.0F,
                           std::max(0.0F, node->contentHeight - node->logical.height));
            if (next != node->scroll) {
                node->scroll = next;
                dirty(id);
                return true;
            }
        }
        id = node->parent;
    }
    return false;
}

bool UiTree::Impl::key(const platform::KeyEvent& data) {
    using platform::KeyCode;
    if (data.key == KeyCode::LeftShift || data.key == KeyCode::RightShift) {
        (data.key == KeyCode::LeftShift ? leftShift : rightShift) = data.pressed;
        const auto* focused = nodes.get(focus);
        return focused != nullptr && focused->field.has_value();
    }
    if (data.key == KeyCode::LeftControl || data.key == KeyCode::RightControl) {
        (data.key == KeyCode::LeftControl ? leftControl : rightControl) = data.pressed;
        return false;
    }
    if (data.key == KeyCode::Tab) {
        return !data.pressed ? focus.isValid() : tab(leftShift || rightShift);
    }
    auto* node = nodes.get(focus);
    if (node == nullptr) {
        return false;
    }
    if (node->field) {
        return fieldKey(*node, *node->field, data);
    }
    if ((node->desc.kind == UiKind::Button || node->desc.kind == UiKind::Toggle) &&
        (data.key == KeyCode::Enter || data.key == KeyCode::Space)) {
        return !data.pressed || activate(focus);
    }
    if (const auto direction = arrow(data.key)) {
        return !data.pressed || navigate(*direction);
    }
    return false;
}

bool UiTree::Impl::keyRepeat(platform::KeyCode key) {
    using platform::KeyCode;
    const auto* node = nodes.get(focus);
    if (node == nullptr || key == KeyCode::Tab || key == KeyCode::Enter) {
        return false;
    }
    return (node->field || node->desc.kind == UiKind::Slider) &&
           this->key({.key = key, .pressed = true});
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
    if (!data.pressed) {
        return true;
    }
    if (!node.paragraph) {
        refreshText(node);
    }
    const TextLayout empty;
    const auto& text = node.paragraph ? *node.paragraph : empty;
    if (((leftControl || rightControl) && fieldShortcut(field, data.key, text)) ||
        field.key(data.key, text, leftShift || rightShift)) {
        fieldEdited(node, field);
    }
    return true;
}

bool UiTree::Impl::fieldShortcut(UiTextField& field, platform::KeyCode key,
                                 const TextLayout& text) {
    using platform::KeyCode;
    const bool shift = leftShift || rightShift;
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
    } else if (key == KeyCode::Y || (key == KeyCode::Z && shift)) {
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

bool UiTree::route(const platform::WindowEventPayload& event) {
    using namespace platform;
    if (const auto* resize = std::get_if<ResizeEvent>(&event)) {
        layout(*resize);
        return false;
    }
    if (const auto* focusEvent = std::get_if<FocusEvent>(&event)) {
        if (!focusEvent->focused) {
            impl_->setFocus({});
            impl_->capture = {};
            impl_->dragging = false;
            impl_->hover = {};
            impl_->leftShift = false;
            impl_->rightShift = false;
            impl_->leftControl = false;
            impl_->rightControl = false;
        }
        return false;
    }
    if (const auto* move = std::get_if<MouseMoveEvent>(&event)) {
        return impl_->pointer(*move);
    }
    if (const auto* data = std::get_if<MouseButtonEvent>(&event)) {
        return impl_->button(*data);
    }
    if (const auto* data = std::get_if<ScrollEvent>(&event)) {
        return impl_->wheel(*data);
    }
    if (const auto* repeat = std::get_if<KeyRepeatEvent>(&event)) {
        return impl_->keyRepeat(repeat->key);
    }
    if (const auto* data = std::get_if<KeyEvent>(&event)) {
        return impl_->key(*data);
    }
    auto* node = impl_->nodes.get(impl_->focus);
    if (node == nullptr || !node->field) {
        return false;
    }
    if (!node->paragraph) {
        impl_->refreshText(*node);
    }
    const TextLayout empty;
    const auto& text = node->paragraph ? *node->paragraph : empty;
    bool handled = false;
    if (const auto* ime = std::get_if<TextInputEvent>(&event)) {
        handled = node->field->apply(*ime, text);
    } else if (const auto* plain = std::get_if<TextEvent>(&event)) {
        handled = node->field->apply(*plain, text);
    } else if (const auto* paste = std::get_if<PasteEvent>(&event);
               paste != nullptr && std::exchange(impl_->pasting, false)) {
        node->field->paste(paste->utf8);
        handled = true;
    }
    if (handled) {
        impl_->fieldEdited(*node, *node->field);
    }
    return handled;
}

platform::CursorShape UiTree::Impl::cursorShape() const {
    const auto* node = nodes.get(capture.isValid() ? capture : interactive(hover));
    if (node == nullptr) {
        return platform::CursorShape::Arrow;
    }
    if (node->field) {
        return platform::CursorShape::Text;
    }
    return node->desc.draggable ? platform::CursorShape::ResizeHorizontal
                                : platform::CursorShape::Arrow;
}

void UiTree::sync(platform::Window& window) {
    if (const auto state = takeTextInputState()) {
        window.setTextInput(*state);
    }
    if (auto text = std::exchange(impl_->copied, {})) {
        window.setClipboard(std::move(*text));
    }
    if (std::exchange(impl_->pasteRequested, false)) {
        window.requestPaste();
    }
    if (const auto shape = impl_->cursorShape(); shape != impl_->cursor) {
        impl_->cursor = shape;
        window.setCursor(shape);
    }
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

bool UiTree::focus(UiNodeId id) {
    const auto* node = impl_->nodes.get(id);
    if (node == nullptr || !uiFocusable(node->desc.kind)) {
        return false;
    }
    for (UiNodeId cur = id; cur.isValid();) {
        const auto* current = impl_->nodes.get(cur);
        if (current == nullptr || !current->desc.shown) {
            return false;
        }
        cur = current->parent;
    }
    impl_->setFocus(id);
    return true;
}

bool UiTree::selectAll(UiNodeId id) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr || !node->field) {
        return false;
    }
    node->field->selectAll();
    return true;
}

Result<void> UiTree::activate(UiNodeId id) {
    const auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "no such UI node");
    }
    const auto kind = node->desc.kind;
    if (kind != UiKind::Button && kind != UiKind::Toggle && kind != UiKind::TextField) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("UI node '{}' is not a button, toggle or text field", node->desc.id));
    }
    if (!visible(id)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("UI node '{}' is not visible", node->desc.id));
    }
    impl_->setFocus(id);
    impl_->activate(id);
    return {};
}

} // namespace kagami::render_2d
