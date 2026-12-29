// SPDX-License-Identifier: Apache-2.0
#include "floating.hpp"

#include "icons.hpp"

#include <algorithm>
#include <cstddef>
#include <format>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiNodeId;

Hints::Hints(ui::UiTree& tree) : tree_(&tree) {
    Kit kit(tree);
    popup_ = kit.floating("hint", {.style = {.padding = 5,
                                             .paddingX = 4,
                                             .gap = 10,
                                             .maxWidth = 320,
                                             .direction = UiDirection::Row}});
    text_ = kit.text(popup_, "hint-text", "");
    key_ = kit.text(popup_, "hint-key", "", theme::kSecondary);
}

void Hints::add(UiNodeId control, std::string text, std::string key) {
    hints_.push_back({.control = control, .text = std::move(text), .key = std::move(key)});
}

const Hints::Hint* Hints::underPointer() const {
    UiNodeId id = tree_->hovered();
    while (id.isValid()) {
        const auto hint = std::ranges::find(hints_, id, &Hint::control);
        if (hint != hints_.end()) {
            return &*hint;
        }
        id = tree_->parent(id);
    }
    return nullptr;
}

bool Hints::update(float seconds) {
    constexpr float kDelay = 0.5F;
    const Hint* hint = underPointer();
    const UiNodeId control = hint == nullptr ? UiNodeId{} : hint->control;
    const bool left = control != over_;
    if (left) {
        over_ = control;
        rested_ = 0.0F;
        pressed_ = false;
    }
    pressed_ = pressed_ || tree_->captured().isValid();
    const bool closed = (left || pressed_) && tree_->closePopup(popup_);
    rested_ += seconds;
    if (hint == nullptr || pressed_ || rested_ < kDelay || tree_->describe(popup_)->shown) {
        return closed;
    }
    tree_->setText(text_, hint->text);
    tree_->setText(key_, hint->key);
    tree_->setShown(key_, !hint->key.empty());
    return tree_->openPopup(popup_, {.kind = ui::UiPopupKind::Hint, .anchor = control, .gap = 6}) ||
           closed;
}

Dialog::Dialog(ui::UiTree& tree, std::string id, std::string title, std::string text,
               std::vector<Button> buttons)
    : tree_(&tree), id_(std::move(id)), buttons_(std::move(buttons)) {
    Kit kit(tree);
    popup_ = kit.add(tree.root(),
                     {.id = id_,
                      .style = {.mainAlign = UiAlign::Center, .crossAlign = UiAlign::Center},
                      .paint = {.fill = theme::kBackdrop},
                      .shown = false});
    panel_ = kit.add(popup_, {.id = id_ + "-panel",
                              .style = {.padding = 16, .gap = 12},
                              .width = 360,
                              .paint = {.fill = theme::kSection,
                                        .border = theme::kEdge,
                                        .radius = theme::kFloatingRadius,
                                        .borderWidth = 1.0F},
                              .shadow = theme::kFloating,
                              .transition = theme::kFade});
    kit.add(panel_, {.kind = ui::UiKind::Text,
                     .id = id_ + "-title",
                     .text = std::move(title),
                     .textStyle = {theme::kPrimary, theme::kTitleFont}});
    kit.add(panel_, {.kind = ui::UiKind::Text,
                     .id = id_ + "-text",
                     .text = std::move(text),
                     .textStyle = {theme::kText, theme::kFont}});
    field_ = kit.field(panel_, id_ + "-input", {});
    tree.setShown(field_, false);
    const auto row = kit.add(
        panel_, {.id = id_ + "-buttons",
                 .style = {.gap = 8, .direction = UiDirection::Row, .mainAlign = UiAlign::End}});
    for (const Button& button : buttons_) {
        kit.button(row, button.id, button.title, button.look);
    }
}

void Dialog::open() {
    open_ = tree_->openPopup(
        popup_, {.kind = ui::UiPopupKind::Dialog, .placement = ui::UiPlacement::Window});
    // The panel fades in, and the ground does not: it would leave a strip of the window bare.
    tree_->setShown(panel_, false);
    tree_->setShown(panel_, true);
    const bool loses = buttons_.back().look == ButtonLook::Danger;
    tree_->focus(tree_->find((loses ? buttons_.front() : buttons_.back()).id));
}

void Dialog::ask(std::string title, std::string text, std::optional<std::string> input) {
    tree_->setText(tree_->find(id_ + "-title"), std::move(title));
    tree_->setText(tree_->find(id_ + "-text"), std::move(text));
    tree_->setShown(field_, input.has_value());
    if (input) {
        tree_->setText(field_, std::move(*input));
    }
    open();
    if (input) {
        tree_->focus(field_);
        tree_->selectAll(field_);
    }
}

std::string Dialog::input() const {
    return tree_->describe(field_)->text;
}

std::optional<std::string> Dialog::handle(const ui::UiEvent& event) {
    if (!open_) {
        return std::nullopt;
    }
    if (event.kind == ui::UiEventKind::Submit && event.id == id_ + "-input") {
        open_ = false;
        tree_->closePopup(popup_);
        return buttons_.back().id;
    }
    if (event.id == id_ && event.kind == ui::UiEventKind::Closed) {
        if (tree_->visible(popup_)) {
            return std::nullopt; // It is open again: the event is of the last time.
        }
        open_ = false;
        return buttons_.front().id;
    }
    if (event.kind != ui::UiEventKind::Activate ||
        !std::ranges::contains(buttons_, event.id, &Button::id)) {
        return std::nullopt;
    }
    open_ = false;
    tree_->closePopup(popup_);
    return event.id;
}

Toasts::Toasts(ui::UiTree& tree) : tree_(&tree) {
    popup_ = Kit(tree).add(
        tree.root(),
        {.id = "toasts",
         .style = {.padding = 16, .gap = 8, .mainAlign = UiAlign::End, .crossAlign = UiAlign::End},
         .shown = false});
}

void Toasts::show(std::string text, Tone tone) {
    constexpr std::size_t kMost = 4;
    constexpr float kSeconds = 4.0F;
    if (toasts_.size() == kMost) {
        remove(1);
    }
    const auto [icon, color] = [tone] -> std::pair<ui::UiIcon, std::uint32_t> {
        switch (tone) {
        case Tone::Info:
            return {icons::kInfo, theme::kSecondary};
        case Tone::Good:
            return {icons::kCheck, theme::kGood};
        case Tone::Warning:
            return {icons::kWarning, theme::kAccent};
        case Tone::Danger:
            return {icons::kWarning, theme::kDanger};
        }
        std::unreachable();
    }();
    Kit kit(*tree_);
    const std::string id = std::format("toast-{}", shown_++);
    const auto toast = kit.add(popup_, {.id = id,
                                        .style = {.padding = 8,
                                                  .paddingX = 4,
                                                  .gap = 8,
                                                  .maxWidth = 360,
                                                  .direction = UiDirection::Row},
                                        .paint = {.fill = theme::kSection,
                                                  .border = theme::kEdge,
                                                  .radius = theme::kFloatingRadius,
                                                  .borderWidth = 1.0F},
                                        .shadow = theme::kFloating,
                                        .transition = theme::kFade,
                                        .shown = false});
    kit.icon(toast, id + "-icon", icon, color);
    kit.add(toast, {.kind = ui::UiKind::Text,
                    .id = id + "-text",
                    .style = {.maxWidth = 312},
                    .text = std::move(text),
                    .textStyle = {theme::kText, theme::kFont}});
    tree_->setShown(toast, true);
    toasts_.push_back({.node = toast, .left = kSeconds});
    tree_->closePopup(popup_); // Opens again above what has opened since.
    tree_->openPopup(popup_, {.kind = ui::UiPopupKind::Hint, .placement = ui::UiPlacement::Window});
}

void Toasts::remove(std::size_t count) {
    const auto end = toasts_.begin() + static_cast<std::ptrdiff_t>(count);
    std::for_each(toasts_.begin(), end, [this](const Toast& toast) { tree_->remove(toast.node); });
    toasts_.erase(toasts_.begin(), end);
    if (toasts_.empty()) {
        tree_->closePopup(popup_);
    }
}

bool Toasts::update(float seconds) {
    for (Toast& toast : toasts_) {
        toast.left -= seconds;
    }
    const auto gone = std::ranges::count_if(toasts_, [](const Toast& t) { return t.left <= 0.0F; });
    if (gone > 0) {
        remove(static_cast<std::size_t>(gone));
    }
    return gone > 0;
}

} // namespace kagami::widgets
