// SPDX-License-Identifier: Apache-2.0
#include "fields.hpp"

#include "icons.hpp"
#include "kit.hpp"
#include "parse_number.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiKind;
using ui::UiNodeId;

NumberField::NumberField(ui::UiTree& tree, UiNodeId parent, Desc desc)
    : tree_(&tree), desc_(std::move(desc)) {
    Kit kit(tree);
    const auto cell = kit.add(parent, {.id = desc_.id + "-cell",
                                       .style = {.grow = 1, .direction = ui::UiDirection::Row},
                                       .width = 1,
                                       .height = theme::kRow});
    button_ = kit.add(cell, {.kind = UiKind::Button,
                             .id = desc_.id,
                             .style = {.paddingX = 6,
                                       .gap = 5,
                                       .grow = 1,
                                       .direction = ui::UiDirection::Row,
                                       .crossAlign = ui::UiAlign::Center},
                             .width = 1,
                             .height = theme::kRow,
                             .paint = {.fill = theme::kField,
                                       .accent = theme::kAccent,
                                       .radius = theme::kRadius,
                                       .hover = theme::kRaised},
                             .transition = theme::kFade,
                             .draggable = true});
    if (!desc_.label.empty()) {
        kit.text(button_, desc_.id + "-label", desc_.label, desc_.labelColor);
    }
    text_ = kit.text(button_, desc_.id + "-value", "", theme::kPrimary);
    input_ = kit.add(
        cell, {.kind = UiKind::TextField,
               .id = desc_.id + "-input",
               .style = {.padding = 3, .paddingX = 3, .grow = 1},
               .width = 1,
               .height = theme::kRow,
               .textStyle = {theme::kPrimary, theme::kFont},
               .paint = {.fill = theme::kField, .accent = theme::kAccent, .radius = theme::kRadius},
               .purpose = platform::TextInputPurpose::Number,
               .shown = false});
    show();
}

std::string NumberField::format() const {
    // Adding zero turns -0 into 0.
    const double unit = std::pow(10.0, desc_.decimals);
    return std::format("{:.{}f}", (std::round(value_ * unit) / unit) + 0.0, desc_.decimals);
}

void NumberField::show() {
    tree_->setText(text_, format());
    tree_->setTextColor(text_, dragged_ ? theme::kAccent : theme::kPrimary);
}

void NumberField::set(double value) {
    cancel();
    dragged_.reset();
    value_ = value;
    show();
}

bool NumberField::change(double value) {
    const double unit = std::pow(10.0, desc_.decimals);
    const double next = std::clamp(std::round(value * unit) / unit, desc_.least, desc_.most);
    const bool changed = std::exchange(value_, next) != next;
    show();
    return changed;
}

void NumberField::edit() {
    typing_ = true;
    tree_->setShown(button_, false);
    tree_->setShown(input_, true);
    tree_->setText(input_, format());
    tree_->focus(input_);
    tree_->selectAll(input_);
}

bool NumberField::cancel() {
    if (!std::exchange(typing_, false)) {
        return false;
    }
    tree_->setShown(input_, false);
    tree_->setShown(button_, true);
    return true;
}

bool NumberField::finish() {
    const std::string text = tree_->describe(input_)->text;
    if (!cancel() || text == format()) {
        return false; // The shown digits must not round the value.
    }
    const auto typed = app::parseNumber<double>(text);
    return typed && std::isfinite(*typed) && change(*typed);
}

bool NumberField::handle(const ui::UiEvent& event) {
    if (event.id == desc_.id + "-input") {
        const bool left =
            event.kind == ui::UiEventKind::FocusChanged && !std::get<bool>(event.value);
        return (left || event.kind == ui::UiEventKind::Submit) && finish();
    }
    if (event.id != desc_.id) {
        return false;
    }
    switch (event.kind) {
    case ui::UiEventKind::Activate:
        edit();
        return false;
    case ui::UiEventKind::Drag: {
        const ui::UiModifiers held = tree_->modifiers();
        const double pixels =
            std::get<float>(event.value) * (held.shift ? 0.1 : 1.0) * (held.control ? 10.0 : 1.0);
        const double from = dragged_.value_or(value_);
        // A relative drag starts from the smallest step, or it would never leave zero.
        const double size =
            desc_.relative ? std::max(std::abs(from), std::pow(10.0, -desc_.decimals)) : 1.0;
        dragged_ = std::clamp(from + (pixels * desc_.step * size), desc_.least, desc_.most);
        return change(*dragged_);
    }
    case ui::UiEventKind::DragEnd:
        dragged_.reset();
        show();
        return false;
    case ui::UiEventKind::ValueChanged:
    case ui::UiEventKind::FocusChanged:
    case ui::UiEventKind::Submit:
    case ui::UiEventKind::DoubleClick:
    case ui::UiEventKind::ContextMenu:
    case ui::UiEventKind::CarryStart:
    case ui::UiEventKind::Drop:
    case ui::UiEventKind::Closed:
    case ui::UiEventKind::Shortcut:
        return false;
    }
    std::unreachable();
}

SearchField::SearchField(ui::UiTree& tree, UiNodeId parent, const std::string& id,
                         std::string placeholder)
    : tree_(&tree), id_(id) {
    Kit kit(tree);
    frame_ = kit.add(parent, {.id = id + "-frame",
                              .style = {.paddingX = 4,
                                        .direction = ui::UiDirection::Row,
                                        .crossAlign = ui::UiAlign::Center},
                              .height = theme::kRow});
    kit.icon(frame_, id + "-icon", icons::kSearch);
    input_ = kit.add(frame_, {.kind = UiKind::TextField,
                              .id = id,
                              .style = {.padding = 3, .paddingX = 2, .grow = 1},
                              .width = 1,
                              .height = theme::kRow,
                              .textStyle = {theme::kPrimary, theme::kFont},
                              .paint = {.fill = 0U, .accent = theme::kAccent, .borderWidth = 0.0F},
                              .placeholder = std::move(placeholder)});
    clear_ = kit.iconButton(frame_, id + "-clear", icons::kClose);
    show(false);
}

void SearchField::show(bool focused) {
    tree_->setPaint(frame_, {.fill = theme::kField,
                             .border = focused ? theme::kAccent : 0U,
                             .radius = theme::kRadius,
                             .borderWidth = 1.0F});
    tree_->setShown(clear_, !text_.empty());
}

bool SearchField::handle(const ui::UiEvent& event) {
    if (event.id == id_ + "-clear" && event.kind == ui::UiEventKind::Activate) {
        text_.clear();
        tree_->setText(input_, "");
        tree_->focus(input_);
        show(true);
        return true;
    }
    if (event.id != id_) {
        return false;
    }
    if (event.kind == ui::UiEventKind::FocusChanged) {
        show(std::get<bool>(event.value));
    }
    if (event.kind != ui::UiEventKind::ValueChanged) {
        return false;
    }
    text_ = std::get<std::string>(event.value);
    show(tree_->focused() == input_);
    return true;
}

} // namespace kagami::widgets
