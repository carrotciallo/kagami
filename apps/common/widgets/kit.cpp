// SPDX-License-Identifier: Apache-2.0
#include "kit.hpp"

#include <kagami/core/assert.hpp>

#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiKind;
using ui::UiNodeId;

namespace {

struct ButtonColors {
    std::uint32_t fill = 0;
    std::uint32_t border = 0;
    std::uint32_t text = 0;
    std::optional<std::uint32_t> hover; ///< None is a lighter fill.
};

ButtonColors colorsOf(ButtonLook look) {
    switch (look) {
    case ButtonLook::Normal:
        return {.fill = theme::kButton,
                .border = theme::kEdge,
                .text = theme::kPrimary,
                .hover = theme::kButtonRaised};
    case ButtonLook::Primary:
        return {.fill = theme::kAccent, .text = theme::kOnAccent, .hover = {}};
    case ButtonLook::Danger:
        return {.fill = theme::kDanger, .text = theme::kOnDanger, .hover = {}};
    case ButtonLook::Quiet:
        return {.text = theme::kText, .hover = theme::kRaised};
    }
    std::unreachable();
}

ui::UiPaint fieldPaint(bool invalid) {
    return {.fill = theme::kField,
            .border = invalid ? theme::kDanger : 0U,
            .accent = invalid ? theme::kDanger : theme::kAccent,
            .radius = theme::kRadius};
}

ui::UiPaint rowPaint(std::uint32_t fill) {
    return {.fill = fill,
            .accent = theme::kAccent,
            .radius = theme::kRadius,
            .hover = fill != 0U ? fill : theme::kRaised};
}

} // namespace

UiNodeId Kit::add(UiNodeId parent, ui::UiNodeDesc desc) {
    const auto id = tree_->add(parent, std::move(desc));
    KAGAMI_ASSERT(id.has_value(), "a component cannot add its nodes");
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

UiNodeId Kit::number(UiNodeId parent, std::string id, std::string text, std::uint32_t color,
                     float width) {
    return add(parent, {.kind = UiKind::Text,
                        .id = std::move(id),
                        .width = width,
                        .text = std::move(text),
                        .textStyle = {color, theme::kNumberFont},
                        .font = tree_->numberFont(),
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
    return add(parent, {.kind = UiKind::Button,
                        .id = std::move(id),
                        .style = {.paddingX = 8,
                                  .gap = 6,
                                  .direction = ui::UiDirection::Row,
                                  .crossAlign = ui::UiAlign::Center},
                        .height = height,
                        .paint = rowPaint(0U),
                        .transition = theme::kFade});
}

void Kit::setRowFill(UiNodeId row, std::uint32_t fill) {
    tree_->setPaint(row, rowPaint(fill));
}

void Kit::spacer(UiNodeId parent, std::string id) {
    add(parent, {.id = std::move(id), .style = {.grow = 1}, .width = 1, .height = 1});
}

UiNodeId Kit::button(UiNodeId parent, const std::string& id, std::string title, ButtonLook look,
                     ui::UiIcon icon) {
    const ButtonColors colors = colorsOf(look);
    const auto button = add(parent, {.kind = UiKind::Button,
                                     .id = id,
                                     .style = {.paddingX = 12,
                                               .gap = 6,
                                               .direction = ui::UiDirection::Row,
                                               .mainAlign = ui::UiAlign::Center,
                                               .crossAlign = ui::UiAlign::Center},
                                     .height = theme::kRow,
                                     .paint = {.fill = colors.fill,
                                               .border = colors.border,
                                               .accent = theme::kAccent,
                                               .radius = theme::kRadius,
                                               .borderWidth = 1.0F,
                                               .hover = colors.hover},
                                     .transition = theme::kFade});
    if (!icon.empty()) {
        this->icon(button, id + "-icon", icon, colors.text);
    }
    text(button, id + "-title", std::move(title), colors.text);
    return button;
}

UiNodeId Kit::iconButton(UiNodeId parent, const std::string& id, ui::UiIcon icon) {
    const auto button = add(parent, {.kind = UiKind::Button,
                                     .id = id,
                                     .style = {.direction = ui::UiDirection::Row,
                                               .mainAlign = ui::UiAlign::Center,
                                               .crossAlign = ui::UiAlign::Center},
                                     .width = theme::kRow,
                                     .height = theme::kRow,
                                     .paint = {.fill = 0U,
                                               .accent = theme::kAccent,
                                               .radius = theme::kRadius,
                                               .hover = theme::kRaised},
                                     .transition = theme::kFade});
    this->icon(button, id + "-icon", icon, theme::kText);
    return button;
}

UiNodeId Kit::toggle(UiNodeId parent, std::string id, bool on) {
    return add(parent, {.kind = UiKind::Toggle,
                        .id = std::move(id),
                        .width = 29,
                        .height = 16,
                        .paint = {.fill = theme::kThumb, .accent = theme::kAccent},
                        .value = on ? 1.0F : 0.0F,
                        .transition = theme::kFade});
}

UiNodeId Kit::slider(UiNodeId parent, std::string id, float value) {
    return add(parent, {.kind = UiKind::Slider,
                        .id = std::move(id),
                        .style = {.grow = 1},
                        .width = 1,
                        .height = 14,
                        .paint = {.fill = theme::kThumb, .accent = theme::kAccent},
                        .value = value,
                        .transition = theme::kFade});
}

UiNodeId Kit::field(UiNodeId parent, std::string id, std::string text, std::string placeholder) {
    return add(parent, {.kind = UiKind::TextField,
                        .id = std::move(id),
                        .style = {.padding = 3, .paddingX = 3},
                        .height = theme::kRow,
                        .text = std::move(text),
                        .textStyle = {theme::kPrimary, theme::kFont},
                        .paint = fieldPaint(false),
                        .placeholder = std::move(placeholder)});
}

void Kit::setInvalid(UiNodeId field, bool invalid) {
    tree_->setPaint(field, fieldPaint(invalid));
}

UiNodeId Kit::floating(std::string id, ui::UiNodeDesc desc) {
    desc.id = std::move(id);
    desc.paint = {.fill = theme::kSection,
                  .border = theme::kEdge,
                  .radius = theme::kFloatingRadius,
                  .borderWidth = 1.0F,
                  .thumb = theme::kThumb};
    desc.shadow = theme::kFloating;
    desc.transition = theme::kFade;
    desc.shown = false;
    return add(tree_->root(), std::move(desc));
}

} // namespace kagami::widgets
