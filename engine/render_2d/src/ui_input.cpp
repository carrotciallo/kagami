// SPDX-License-Identifier: Apache-2.0
#include "ui_internal.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <utility>

namespace kagami::render_2d {
namespace {

constexpr float kDragStart = 3.0F; ///< Logical pixels; a click may move a little.

} // namespace

bool uiContains(UiRect rect, float x, float y) {
    return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

bool uiFocusable(UiKind kind) {
    return kind == UiKind::Button || kind == UiKind::Toggle || kind == UiKind::Slider ||
           kind == UiKind::TextField;
}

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
        if (node == nullptr || node->hint || !uiContains(node->clip, x, y)) {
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

UiNodeId UiTree::Impl::underPointer() const {
    const UiNodeId id = hit(root, mouseX, mouseY);
    const auto dialog = std::ranges::find(popups.rbegin(), popups.rend(), UiPopupKind::Dialog,
                                          [](const Popup& popup) { return popup.desc.kind; });
    const bool reached =
        dialog == popups.rend() || std::any_of(popups.rbegin(), std::next(dialog),
                                               [&](auto& popup) { return within(id, popup.id); });
    return reached ? id : UiNodeId{};
}

UiNodeId UiTree::Impl::interactive(UiNodeId id) const {
    const auto* node = nodes.get(id);
    while (node != nullptr && !uiFocusable(node->desc.kind)) {
        id = node->parent;
        node = nodes.get(id);
    }
    return node == nullptr || !enabled(id) ? UiNodeId{} : id;
}

bool UiTree::Impl::enabled(UiNodeId id) const {
    const auto* node = nodes.get(id);
    while (node != nullptr && node->desc.enabled) {
        node = nodes.get(node->parent);
    }
    return node == nullptr;
}

UiNodeId UiTree::Impl::scrollBar(UiNodeId under) const {
    constexpr float kReach = 10.0F; // Wider than the thumb.
    const auto scale = static_cast<float>(viewport.scale);
    const auto* node = nodes.get(under);
    while (node != nullptr && !uiScrollBar(*node, scale)) {
        under = node->parent;
        node = nodes.get(under);
    }
    const bool hit =
        node != nullptr && mouseX >= node->pixels.x + node->pixels.width - (kReach * scale);
    return hit && enabled(under) ? under : UiNodeId{};
}

void UiTree::Impl::scrollTo(UiNodeRecord& node) {
    const auto bar = uiScrollBar(node, static_cast<float>(viewport.scale));
    if (!bar || bar->travel <= 0.0F) {
        return;
    }
    const float at = std::clamp((mouseY - grab - bar->top) / bar->travel, 0.0F, 1.0F);
    node.scroll = at * (node.contentHeight - node.logical.height);
    dirty(capture);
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
    case UiKind::List:
    case UiKind::Scroll:
        if (node->desc.keys) {
            emit(UiEventKind::Activate, *node);
        }
        return node->desc.keys;
    case UiKind::Box:
    case UiKind::Text:
    case UiKind::Image:
    case UiKind::Slider:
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

void UiTree::Impl::point(const UiNodeRecord& node) {
    const UiRect& box = node.pixels;
    if (box.width > 0.0F && box.height > 0.0F) {
        emit(UiEventKind::Point, node,
             UiPoint{std::clamp((mouseX - box.x) / box.width, 0.0F, 1.0F),
                     std::clamp((mouseY - box.y) / box.height, 0.0F, 1.0F)});
    }
}

std::optional<UiPoint> UiTree::pointerIn(UiNodeId id) const {
    const auto box = rect(id);
    if (!box) {
        return std::nullopt;
    }
    return UiPoint{(impl_->mouseX - box->x) / box->width, (impl_->mouseY - box->y) / box->height};
}

void UiTree::Impl::drag(const UiNodeRecord& node) {
    const auto scale = static_cast<float>(viewport.scale);
    const UiDrag way = node.desc.drag;
    const UiPoint moved{.x = way == UiDrag::Vertical ? 0.0F : (mouseX - dragX) / scale,
                        .y = way == UiDrag::Horizontal ? 0.0F : (mouseY - dragY) / scale};
    if (!dragging && std::max(std::abs(moved.x), std::abs(moved.y)) < kDragStart) {
        return;
    }
    dragging = true;
    if (moved == UiPoint{}) {
        return;
    }
    dragX = mouseX;
    dragY = mouseY;
    if (way == UiDrag::Horizontal || way == UiDrag::Vertical) {
        emit(UiEventKind::Drag, node, moved.x + moved.y);
    } else {
        emit(UiEventKind::Drag, node, moved);
    }
}

void UiTree::Impl::carry(const UiNodeRecord& node) {
    const float moved = std::max(std::abs(mouseX - dragX), std::abs(mouseY - dragY)) /
                        static_cast<float>(viewport.scale);
    if (!dragging && moved < kDragStart) {
        return;
    }
    if (!std::exchange(dragging, true)) {
        emit(UiEventKind::CarryStart, node);
    }
    target = accepting(hover);
}

UiNodeId UiTree::Impl::accepting(UiNodeId id) const {
    const std::string& carried = nodes.get(capture)->desc.carries;
    const auto* node = nodes.get(id);
    while (node != nullptr && node->desc.accepts != carried) {
        id = node->parent;
        node = nodes.get(id);
    }
    return node == nullptr || id == capture || !enabled(id) ? UiNodeId{} : id;
}

void UiTree::Impl::endDrag() {
    target = {};
    const auto captured = std::exchange(capture, {});
    if (std::exchange(dragging, false)) {
        emit(UiEventKind::DragEnd, *nodes.get(captured));
    }
}

bool UiTree::Impl::contextMenu(UiNodeId under) {
    const auto* node = nodes.get(under);
    while (node != nullptr && !node->desc.contextMenu) {
        node = nodes.get(node->parent);
    }
    if (node != nullptr) {
        emit(UiEventKind::ContextMenu, *node);
    }
    return node != nullptr;
}

void UiTree::Impl::press(UiNodeId under, std::uint8_t count) {
    if (auto* scrolled = nodes.get(scrollBar(under))) {
        const UiRect thumb = uiScrollBar(*scrolled, static_cast<float>(viewport.scale))
                                 .value_or(UiScrollBar{})
                                 .thumb;
        const bool onThumb = mouseY >= thumb.y && mouseY < thumb.y + thumb.height;
        grab = onThumb ? mouseY - thumb.y : thumb.height / 2.0F;
        capture = scrollBar(under);
        scrollTo(*scrolled);
        return;
    }
    const auto id = interactive(under);
    auto* node = nodes.get(id);
    if (node == nullptr) {
        const UiNodeId holder = focusHolder(under); // Beside its rows.
        setFocus(canFocus(holder) ? holder : UiNodeId{});
        ring = pointerRing;
        return;
    }
    capture = id;
    clicks = count;
    dragX = mouseX;
    dragY = mouseY;
    setFocus(focusHolder(id));
    ring = pointerRing;
    if (node->desc.kind == UiKind::Slider) {
        slide(*node);
    } else if (node->desc.area) {
        point(*node);
    } else if (node->field && node->paragraph) {
        const Origin origin = textOrigin(*node);
        node->field->placeCaret(*node->paragraph, mouseX - origin.x, mouseY - origin.y,
                                modifiers().shift);
        if (count == 2) {
            node->field->selectWord();
        } else if (count > 2) {
            node->field->selectAll();
        }
        revealCaret(*node);
        textStateDirty = true;
    }
}

void UiTree::Impl::lift(UiNodeId under) {
    const auto id = capture;
    const auto* node = nodes.get(id);
    if (dragging) {
        if (const auto* onto = nodes.get(target)) {
            emit(UiEventKind::Drop, *onto, node->desc.id);
        }
        endDrag();
        return;
    }
    capture = {};
    if (node != nullptr && !node->field && interactive(under) == id) {
        activate(id);
        if (clicks == 2 && node->desc.kind == UiKind::Button) {
            emit(UiEventKind::DoubleClick, *node);
        }
    }
}

bool UiTree::Impl::button(const platform::MouseButtonEvent& data) {
    const UiNodeId under = underPointer();
    if (!data.pressed) {
        const bool captured = data.button == platform::MouseButton::Left && capture.isValid();
        if (captured) {
            lift(under);
        }
        return captured;
    }
    if (dismiss(under)) {
        return true;
    }
    if (data.button == platform::MouseButton::Left) {
        press(under, data.clicks);
        return capture.isValid() || modalPopup() != nullptr;
    }
    return (data.button == platform::MouseButton::Right && contextMenu(under)) ||
           modalPopup() != nullptr;
}

bool UiTree::Impl::pointer(const platform::MouseMoveEvent& data) {
    mouseX = static_cast<float>(data.x);
    mouseY = static_cast<float>(data.y);
    hover = underPointer();
    auto* node = nodes.get(capture);
    if (node == nullptr) {
        return false;
    }
    if (node->desc.kind == UiKind::Scroll || node->desc.kind == UiKind::List) {
        scrollTo(*node);
    } else if (node->desc.kind == UiKind::Slider) {
        slide(*node);
    } else if (node->desc.area) {
        point(*node);
    } else if (node->desc.drag != UiDrag::None) {
        drag(*node);
    } else if (!node->desc.carries.empty()) {
        carry(*node);
    } else if (node->field && node->paragraph && clicks == 1) { // Else a word stays selected.
        const Origin origin = textOrigin(*node);
        node->field->placeCaret(*node->paragraph, mouseX - origin.x, mouseY - origin.y, true);
        revealCaret(*node);
        textStateDirty = true;
    }
    return true;
}

bool UiTree::Impl::wheel(const platform::ScrollEvent& data) {
    auto id = underPointer();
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
    return modalPopup() != nullptr;
}

bool UiTree::route(const platform::WindowEventPayload& event) {
    using namespace platform;
    if (const auto* resize = std::get_if<ResizeEvent>(&event)) {
        layout(*resize);
        return false;
    }
    if (const auto* focusEvent = std::get_if<FocusEvent>(&event)) {
        if (!focusEvent->focused) {
            impl_->dismiss({});
            impl_->setFocus({});
            impl_->endDrag();
            impl_->hover = {};
            impl_->held = {};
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
        return impl_->keyRepeat(*repeat);
    }
    if (const auto* data = std::get_if<KeyEvent>(&event)) {
        return impl_->key(*data);
    }
    auto* node = impl_->nodes.get(impl_->focus);
    if (node == nullptr || !node->field) {
        return impl_->modalPopup() != nullptr;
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
    if (dragging && !node->desc.carries.empty() && !target.isValid()) {
        return platform::CursorShape::NotAllowed;
    }
    if (node->field) {
        return platform::CursorShape::Text;
    }
    switch (node->desc.drag) {
    case UiDrag::Horizontal:
        return platform::CursorShape::ResizeHorizontal;
    case UiDrag::Vertical:
        return platform::CursorShape::ResizeVertical;
    case UiDrag::Corner:
        return platform::CursorShape::ResizeCorner;
    case UiDrag::None:
    case UiDrag::Move:
        return platform::CursorShape::Arrow;
    }
    std::unreachable();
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

UiNodeId UiTree::Impl::focusHolder(UiNodeId id) const {
    const auto* node = nodes.get(id);
    if (node == nullptr || node->field || node->desc.kind == UiKind::Slider) {
        return id;
    }
    for (UiNodeId at = id; node != nullptr; node = nodes.get(at)) {
        if (node->desc.keys) {
            return at;
        }
        at = node->parent;
    }
    return id;
}

bool UiTree::Impl::canFocus(UiNodeId id) const {
    const auto* node = nodes.get(id);
    if (node == nullptr || (!uiFocusable(node->desc.kind) && !node->desc.keys)) {
        return false;
    }
    while (node != nullptr && node->desc.shown) {
        node = nodes.get(node->parent);
    }
    return node == nullptr && enabled(id);
}

bool UiTree::focus(UiNodeId id) {
    id = impl_->focusHolder(id);
    if (!impl_->canFocus(id)) {
        return false;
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
    if (!enabled(id)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("UI node '{}' is disabled", node->desc.id));
    }
    impl_->setFocus(impl_->focusHolder(id));
    impl_->activate(id);
    return {};
}

} // namespace kagami::render_2d
