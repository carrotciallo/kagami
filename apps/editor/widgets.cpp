// SPDX-License-Identifier: Apache-2.0
#include "widgets.hpp"

#include "arguments.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

namespace kagami::editor {
namespace ui = render_2d;
using ui::UiKind;
using ui::UiNodeId;

namespace icons {
namespace {
using ui::UiIconPart;

constexpr UiIconPart line(float x0, float y0, float x1, float y1) {
    return {.shape = UiIconPart::Shape::Line, .rect = {x0, y0, x1 - x0, y1 - y0}};
}
constexpr UiIconPart frame(float x, float y, float width, float height, float radius) {
    return {.shape = UiIconPart::Shape::Frame, .rect = {x, y, width, height}, .radius = radius};
}

constexpr std::array kSearchParts{frame(2, 2, 9.5F, 9.5F, 4.75F), line(10.3F, 10.3F, 13.5F, 13.5F)};
constexpr std::array kOpenParts{line(4.5F, 6.5F, 8, 10), line(8, 10, 11.5F, 6.5F)};
constexpr std::array kClosedParts{line(6.5F, 4.5F, 10, 8), line(10, 8, 6.5F, 11.5F)};
constexpr std::array kCheckParts{line(3.5F, 8.5F, 6.5F, 11.5F), line(6.5F, 11.5F, 12.5F, 4.5F)};
constexpr std::array kExpandParts{line(10, 2.5F, 13.5F, 2.5F),   line(13.5F, 2.5F, 13.5F, 6),
                                  line(13.5F, 2.5F, 9.5F, 6.5F), line(6, 13.5F, 2.5F, 13.5F),
                                  line(2.5F, 13.5F, 2.5F, 10),   line(2.5F, 13.5F, 6.5F, 9.5F)};
constexpr std::array kRevertParts{line(3, 6, 6, 3),
                                  line(3, 6, 6, 9),
                                  line(3, 6, 10, 6),
                                  line(10, 6, 12.4F, 7),
                                  line(12.4F, 7, 13.4F, 9.4F),
                                  line(13.4F, 9.4F, 12.4F, 11.8F),
                                  line(12.4F, 11.8F, 10, 12.8F),
                                  line(10, 12.8F, 6, 12.8F)};
constexpr std::array kModelParts{
    line(8, 2, 13.2F, 5),  line(13.2F, 5, 13.2F, 11), line(13.2F, 11, 8, 14),
    line(8, 14, 2.8F, 11), line(2.8F, 11, 2.8F, 5),   line(2.8F, 5, 8, 2),
    line(2.8F, 5, 8, 8),   line(8, 8, 13.2F, 5),      line(8, 8, 8, 14)};
constexpr std::array kSunParts{frame(5, 5, 6, 6, 3),
                               line(8, 1.5F, 8, 2.8F),
                               line(8, 13.2F, 8, 14.5F),
                               line(1.5F, 8, 2.8F, 8),
                               line(13.2F, 8, 14.5F, 8),
                               line(3.4F, 3.4F, 4.3F, 4.3F),
                               line(11.7F, 11.7F, 12.6F, 12.6F),
                               line(3.4F, 12.6F, 4.3F, 11.7F),
                               line(11.7F, 4.3F, 12.6F, 3.4F)};
constexpr std::array kSpotParts{line(6, 2.5F, 10, 2.5F),     line(6, 2.5F, 3.5F, 8.5F),
                                line(10, 2.5F, 12.5F, 8.5F), line(3.5F, 8.5F, 12.5F, 8.5F),
                                line(8, 11, 8, 13.5F),       line(4.5F, 11, 3.5F, 13),
                                line(11.5F, 11, 12.5F, 13)};
constexpr std::array kRectParts{frame(2, 3, 12, 6.5F, 1), line(8, 12, 8, 14), line(4.5F, 12, 4, 14),
                                line(11.5F, 12, 12, 14)};
constexpr std::array kEntityParts{frame(3.5F, 3.5F, 9, 9, 4.5F)};
} // namespace

const UiIcon kSearch = kSearchParts;
const UiIcon kOpen = kOpenParts;
const UiIcon kClosed = kClosedParts;
const UiIcon kCheck = kCheckParts;
const UiIcon kExpand = kExpandParts;
const UiIcon kRevert = kRevertParts;
const UiIcon kModel = kModelParts;
const UiIcon kSun = kSunParts;
const UiIcon kSpot = kSpotParts;
const UiIcon kRect = kRectParts;
const UiIcon kEntity = kEntityParts;
} // namespace icons

UiNodeId Kit::add(UiNodeId parent, ui::UiNodeDesc desc) {
    const auto id = tree_->add(parent, std::move(desc));
    KAGAMI_ASSERT(id.has_value(), "invalid editor layout");
    return *id;
}

UiNodeId Kit::text(UiNodeId parent, std::string id, std::string text, std::uint32_t color,
                   float width) {
    return add(parent, {.kind = UiKind::Text,
                        .id = std::move(id),
                        .width = width,
                        .text = std::move(text),
                        .textStyle = {color, theme::kFont},
                        .maxLines = 1});
}

UiNodeId Kit::icon(UiNodeId parent, std::string id, ui::UiIcon icon, std::uint32_t color) {
    return add(parent, {.id = std::move(id),
                        .width = ui::kUiIconGrid,
                        .height = ui::kUiIconGrid,
                        .textStyle = {color},
                        .icon = icon});
}

UiNodeId Kit::row(UiNodeId parent, std::string id, float height) {
    return add(
        parent,
        {.kind = UiKind::Button,
         .id = std::move(id),
         .style = {.paddingX = 8,
                   .gap = 6,
                   .direction = ui::UiDirection::Row,
                   .crossAlign = ui::UiAlign::Center},
         .height = height,
         .paint = {.fill = 0U, .accent = theme::kAccent, .radius = 3.0F, .hover = theme::kRaised},
         .transition = theme::kFade});
}

void Kit::spacer(UiNodeId parent, std::string id) {
    add(parent, {.id = std::move(id), .style = {.grow = 1}, .width = 1, .height = 1});
}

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
                                       .radius = 3.0F,
                                       .hover = theme::kRaised},
                             .transition = theme::kFade,
                             .draggable = true});
    if (!desc_.label.empty()) {
        kit.text(button_, desc_.id + "-label", desc_.label, desc_.labelColor);
    }
    text_ = kit.text(button_, desc_.id + "-value", "", theme::kPrimary);
    input_ =
        kit.add(cell, {.kind = UiKind::TextField,
                       .id = desc_.id + "-input",
                       .style = {.padding = 3, .paddingX = 3, .grow = 1},
                       .width = 1,
                       .height = theme::kRow,
                       .textStyle = {theme::kPrimary, theme::kFont},
                       .paint = {.fill = theme::kField, .accent = theme::kAccent, .radius = 3.0F},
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

} // namespace kagami::editor
