// SPDX-License-Identifier: Apache-2.0
// Menus, dialogs and hints above the rest of the tree.
#include "ui_internal.hpp"

#include <algorithm>
#include <utility>

namespace kagami::render_2d {

bool UiTree::openPopup(UiNodeId id, const UiPopup& popup) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr || node->parent != impl_->root || !node->parent.isValid() ||
        node->desc.shown) {
        return false;
    }
    node->hint = popup.kind == UiPopupKind::Hint;
    impl_->popups.push_back(
        {.id = id, .desc = popup, .focus = impl_->focus, .x = impl_->mouseX, .y = impl_->mouseY});
    impl_->show(id, true);
    if (!node->hint) {
        impl_->setFocus({});
    }
    return true;
}

bool UiTree::closePopup(UiNodeId id) {
    const auto popup = std::ranges::find(impl_->popups, id, &Impl::Popup::id);
    if (popup == impl_->popups.end()) {
        return false;
    }
    const auto index = static_cast<std::size_t>(popup - impl_->popups.begin());
    if (popup->desc.kind == UiPopupKind::Hint) {
        impl_->closePopup(index);
    } else {
        impl_->closePopups(index);
    }
    return true;
}

void UiTree::Impl::closePopup(std::size_t index) {
    const Popup popup = popups[index];
    popups.erase(popups.begin() + static_cast<std::ptrdiff_t>(index));
    show(popup.id, false);
    emit(UiEventKind::Closed, *nodes.get(popup.id));
    if (popup.desc.kind != UiPopupKind::Hint && !focus.isValid() && canFocus(popup.focus)) {
        setFocus(popup.focus);
    }
}

void UiTree::Impl::closePopups(std::size_t first) {
    while (popups.size() > first) {
        closePopup(popups.size() - 1);
    }
}

const UiTree::Impl::Popup* UiTree::Impl::modalPopup() const {
    const auto top = std::ranges::find_if(popups.rbegin(), popups.rend(), [](const Popup& popup) {
        return popup.desc.kind != UiPopupKind::Hint;
    });
    return top == popups.rend() ? nullptr : &*top;
}

bool UiTree::Impl::dismiss(UiNodeId under) {
    std::size_t first = 0;
    for (std::size_t i = 0; i < popups.size(); ++i) {
        // A menu beside its item stays when the item is pressed: the pointer has opened it already.
        const UiPopup& popup = popups[i].desc;
        const bool item = popup.placement == UiPlacement::Beside && within(under, popup.anchor);
        if (popup.kind == UiPopupKind::Dialog || item || within(under, popups[i].id)) {
            first = i + 1;
        }
    }
    while (first < popups.size() && popups[first].desc.kind != UiPopupKind::Menu) {
        ++first;
    }
    if (first == popups.size()) {
        return false;
    }
    const UiNodeId anchor = popups[first].desc.anchor;
    closePopups(first);
    // Another button takes the press at once; the anchor would only open the menu again.
    return !interactive(under).isValid() || within(under, anchor);
}

std::optional<UiRect> UiTree::Impl::popupRect(const Popup& popup) {
    const auto scale = static_cast<float>(viewport.scale);
    const float width = static_cast<float>(viewport.width) / scale;
    const float height = static_cast<float>(viewport.height) / scale;
    const auto& [kind, placement, anchorId, gap] = popup.desc;
    UiRect anchor;
    switch (placement) {
    case UiPlacement::Window:
        return UiRect{0.0F, 0.0F, width, height};
    case UiPlacement::Pointer: {
        const bool follows = kind == UiPopupKind::Hint;
        anchor = {(follows ? mouseX : popup.x) / scale, (follows ? mouseY : popup.y) / scale};
        break;
    }
    case UiPlacement::Below:
    case UiPlacement::Beside:
        if (!visible(anchorId)) {
            return std::nullopt;
        }
        anchor = nodes.get(anchorId)->logical;
        break;
    }
    const UiLayoutChild size = measure(popup.id, width);
    const auto fit = [](float wanted, float least, float most, float room) {
        return std::min(std::clamp(wanted, least, std::max(least, most)), room);
    };
    const bool beside = placement == UiPlacement::Beside;
    const bool wide = placement == UiPlacement::Below && kind == UiPopupKind::Menu;
    UiRect rect{.width = fit(wide ? std::max(size.width, anchor.width) : size.width,
                             size.style.minWidth, size.style.maxWidth, width),
                .height = fit(size.height, size.style.minHeight, size.style.maxHeight, height)};
    // After the anchor, or before it if only that has the room.
    const auto next = [gap](float start, float length, float own, float room) {
        const float after = start + length + gap;
        const float before = start - gap - own;
        return after + own > room && before >= 0.0F ? before : after;
    };
    rect.x = beside ? next(anchor.x, anchor.width, rect.width, width) : anchor.x;
    rect.y = beside ? anchor.y : next(anchor.y, anchor.height, rect.height, height);
    rect.x = std::clamp(rect.x, 0.0F, width - rect.width);
    rect.y = std::clamp(rect.y, 0.0F, height - rect.height);
    return rect;
}

void UiTree::Impl::layoutPopups() {
    const UiRect window{0.0F, 0.0F, static_cast<float>(viewport.width),
                        static_cast<float>(viewport.height)};
    for (std::size_t i = 0; i < popups.size(); ++i) {
        const auto rect = popupRect(popups[i]);
        if (!rect) {
            closePopups(i);
            return;
        }
        const UiNodeId id = popups[i].id;
        visitLayout(id, *rect, window);
        auto& top = nodes.get(root)->laidOut;
        std::erase(top, id);
        top.push_back(id);
    }
}

} // namespace kagami::render_2d
