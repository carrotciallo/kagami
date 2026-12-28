// SPDX-License-Identifier: Apache-2.0
#include "fields.hpp"

#include "icons.hpp"
#include "kit.hpp"
#include "parse_number.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <tuple>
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
                             .style = {.paddingX = 4,
                                       .gap = 3,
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
                             .drag = ui::UiDrag::Horizontal});
    if (!desc_.label.empty()) {
        kit.text(button_, desc_.id + "-label", desc_.label, desc_.labelColor);
    }
    text_ = kit.add(button_, {.kind = UiKind::Text,
                              .id = desc_.id + "-value",
                              .style = {.grow = 1}, // A long number ends within its cell.
                              .width = 1,
                              .textStyle = {theme::kPrimary, theme::kNumberFont},
                              .font = tree.numberFont(),
                              .maxLines = 1});
    input_ = kit.add(
        cell, {.kind = UiKind::TextField,
               .id = desc_.id + "-input",
               .style = {.padding = 3, .paddingX = 3, .grow = 1},
               .width = 1,
               .height = theme::kRow,
               .textStyle = {theme::kPrimary, theme::kNumberFont},
               .font = tree.numberFont(),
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
    const std::string before = format();
    value_ = value;
    if (format() != before) {
        cancel();
        dragged_.reset();
        show();
    }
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
    case ui::UiEventKind::Point:
    case ui::UiEventKind::Key:
        return false;
    }
    std::unreachable();
}

VectorField::VectorField(ui::UiTree& tree, UiNodeId parent, const NumberField::Desc& each,
                         std::size_t count, bool axes) {
    constexpr std::array kAxes{
        std::tuple{"-x", "X", theme::kAxisX}, std::tuple{"-y", "Y", theme::kAxisY},
        std::tuple{"-z", "Z", theme::kAxisZ}, std::tuple{"-w", "W", theme::kSecondary}};
    KAGAMI_ASSERT(count > 0 && count <= kAxes.size(), "a vector field has one to four numbers");
    for (std::size_t i = 0; i < count; ++i) {
        NumberField::Desc desc = each;
        if (count > 1) {
            const auto& [suffix, label, color] = kAxes[i];
            desc.id += suffix;
            desc.label = axes ? label : "";
            desc.labelColor = color;
        }
        fields_.emplace_back(tree, parent, std::move(desc));
    }
}

std::vector<double> VectorField::values() const {
    std::vector<double> values;
    values.reserve(fields_.size());
    for (const NumberField& field : fields_) {
        values.push_back(field.value());
    }
    return values;
}

void VectorField::set(std::span<const double> values) {
    KAGAMI_ASSERT(values.size() == fields_.size(), "a vector field needs all of its numbers");
    for (std::size_t i = 0; i < values.size(); ++i) {
        fields_[i].set(values[i]);
    }
}

bool VectorField::handle(const ui::UiEvent& event) {
    return std::ranges::any_of(fields_, [&](NumberField& field) { return field.handle(event); });
}

bool VectorField::cancel() {
    return std::ranges::any_of(fields_, [](NumberField& field) { return field.cancel(); });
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
