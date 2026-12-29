// SPDX-License-Identifier: Apache-2.0
#include "color.hpp"

#include "kit.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiNodeId;

namespace {

constexpr float kPadWidth = 216.0F;
constexpr float kPadHeight = 136.0F;
constexpr float kHueHeight = 14.0F;
constexpr float kMark = 12.0F;

double encode(double linear) {
    return linear <= 0.0031308 ? linear * 12.92 : (1.055 * std::pow(linear, 1.0 / 2.4)) - 0.055;
}

double decode(double encoded) {
    return encoded <= 0.04045 ? encoded / 12.92 : std::pow((encoded + 0.055) / 1.055, 2.4);
}

/// The encoded color 0xRRGGBBAA, opaque.
std::uint32_t toPaint(const Color& linear) {
    std::uint32_t out = 0;
    for (const double part : linear) {
        const double encoded = encode(std::clamp(part, 0.0, 1.0));
        out = (out << 8U) | static_cast<std::uint32_t>(std::lround(encoded * 255.0));
    }
    return (out << 8U) | 0xFFU;
}

/// Encoded, at full saturation and value.
Color pure(double hue) {
    const auto part = [hue](double offset) {
        const double at = std::fmod((hue * 6.0) + offset, 6.0);
        return std::clamp(std::abs(at - 3.0) - 1.0, 0.0, 1.0);
    };
    return {part(0.0), part(4.0), part(2.0)};
}

} // namespace

std::optional<Color> fromHex(std::string_view text) {
    if (text.starts_with('#')) {
        text.remove_prefix(1);
    }
    std::uint32_t value = 0;
    const char* last = std::to_address(text.end());
    const auto [end, error] = std::from_chars(std::to_address(text.begin()), last, value, 16);
    if (text.size() != 6 || error != std::errc{} || end != last) {
        return std::nullopt;
    }
    Color out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = decode(static_cast<double>((value >> (16U - (8U * i))) & 0xFFU) / 255.0);
    }
    return out;
}

std::string toHex(const Color& color) {
    return std::format("#{:06X}", toPaint(color) >> 8U);
}

ColorField::ColorField(ui::UiTree& tree, UiNodeId parent, std::string id, const Color& color)
    : tree_(&tree), id_(std::move(id)), color_(color) {
    Kit kit(tree);
    button_ = kit.add(parent, {.kind = ui::UiKind::Button,
                               .id = id_,
                               .style = {.padding = 4,
                                         .gap = 6,
                                         .grow = 1,
                                         .direction = UiDirection::Row,
                                         .crossAlign = UiAlign::Center},
                               .width = 1,
                               .height = theme::kRow,
                               .paint = {.fill = theme::kField,
                                         .accent = theme::kAccent,
                                         .radius = theme::kRadius,
                                         .hover = theme::kRaised},
                               .transition = theme::kFade});
    swatch_ = kit.add(button_, {.id = id_ + "-swatch", .width = 32, .height = theme::kRow - 8.0F});
    text_ = kit.number(button_, id_ + "-value", "", theme::kPrimary);
    addPicker();
    follow();
    show();
}

void ColorField::addPicker() {
    Kit kit(*tree_);
    const ui::UiShadow edge{.color = 0x000000C0U, .blur = 3.0F};
    picker_ = kit.floating(id_ + "-picker", {.style = {.padding = 10, .gap = 10}});
    pad_ = kit.add(picker_, {.kind = ui::UiKind::Button,
                             .id = id_ + "-pad",
                             .width = kPadWidth,
                             .height = kPadHeight,
                             .area = true});
    padMark_ = kit.add(pad_, {.id = id_ + "-pad-mark", .shadow = edge});
    const auto hue = kit.add(picker_, {.kind = ui::UiKind::Button,
                                       .id = id_ + "-hue",
                                       .style = {.direction = UiDirection::Row},
                                       .width = kPadWidth,
                                       .height = kHueHeight,
                                       .paint = {.fill = 0U, .accent = theme::kAccent},
                                       .area = true});
    // Mixed between these six, the hues are exact.
    for (int i = 0; i < 6; ++i) {
        const auto end = [&](int at) {
            Color encoded = pure(static_cast<double>(at) / 6.0);
            for (double& part : encoded) {
                part = decode(part);
            }
            return toPaint(encoded);
        };
        kit.add(hue,
                {.id = std::format("{}-hue-{}", id_, i),
                 .style = {.grow = 1},
                 .paint = {.gradient = ui::UiGradient{end(i), end(i + 1), end(i), end(i + 1)}}});
    }
    hueMark_ = kit.add(hue, {.id = id_ + "-hue-mark", .shadow = edge});
    const ui::UiStyle row{.gap = 6, .direction = UiDirection::Row, .crossAlign = UiAlign::Center};
    const auto compare = kit.add(picker_, {.id = id_ + "-compare", .style = row});
    const auto swatches =
        kit.add(compare, {.id = id_ + "-swatches", .style = {.direction = UiDirection::Row}});
    before_ = kit.add(swatches, {.id = id_ + "-before", .width = 36, .height = theme::kRow});
    now_ = kit.add(swatches, {.id = id_ + "-now", .width = 36, .height = theme::kRow});
    kit.spacer(compare, id_ + "-space");
    hex_ = kit.field(kit.add(compare, {.id = id_ + "-hex-cell", .width = 84}), id_ + "-hex", "");
    const auto numbers =
        kit.add(picker_, {.id = id_ + "-numbers", .style = row, .width = kPadWidth});
    for (const auto& [part, color] : {std::pair{"R", theme::kAxisX}, std::pair{"G", theme::kAxisY},
                                      std::pair{"B", theme::kAxisZ}}) {
        parts_.emplace_back(*tree_, numbers,
                            NumberField::Desc{.id = std::format("{}-{}", id_, part),
                                              .label = part,
                                              .labelColor = color,
                                              .step = 0.005,
                                              .least = 0,
                                              .most = 1});
    }
}

void ColorField::set(const Color& color, bool mixed) {
    // A color that went through floats is still the picked one.
    const bool same = std::ranges::equal(color, color_,
                                         [](double a, double b) { return std::abs(a - b) < 1e-6; });
    if (!same || std::exchange(mixed_, mixed) != mixed) {
        mixed_ = mixed;
        color_ = color;
        follow();
        show();
    }
}

void ColorField::follow() {
    Color encoded = color_;
    for (double& part : encoded) {
        part = encode(std::clamp(part, 0.0, 1.0));
    }
    const auto [r, g, b] = encoded;
    const double most = std::max({r, g, b});
    const double range = most - std::min({r, g, b});
    hsv_.value = most;
    if (most > 0.0) {
        hsv_.saturation = range / most;
    }
    if (range > 0.0) {
        double sixth = 4.0 + ((r - g) / range);
        if (most == r) {
            sixth = std::fmod(((g - b) / range) + 6.0, 6.0);
        } else if (most == g) {
            sixth = 2.0 + ((b - r) / range);
        }
        hsv_.hue = sixth / 6.0;
    }
}

void ColorField::setHsv(const Hsv& hsv) {
    hsv_ = hsv;
    const Color full = pure(hsv.hue);
    for (std::size_t i = 0; i < full.size(); ++i) {
        color_[i] = decode(hsv.value * std::lerp(1.0, full[i], hsv.saturation));
    }
    show();
}

void ColorField::show() {
    const std::uint32_t paint = toPaint(color_);
    const std::string hex = toHex(color_);
    tree_->setPaint(swatch_, {.fill = mixed_ ? 0U : paint, .radius = 2.0F});
    tree_->setPaint(now_, {.fill = paint});
    tree_->setText(text_, mixed_ ? std::string(kMixed) : hex);
    if (tree_->focused() != hex_) {
        tree_->setText(hex_, hex);
        Kit(*tree_).setInvalid(hex_, false);
    }
    Color full = pure(hsv_.hue);
    for (double& part : full) {
        part = decode(part);
    }
    tree_->setPaint(pad_, {.accent = theme::kAccent,
                           .radius = 2.0F,
                           .gradient = ui::UiGradient{0xFFFFFFFFU, toPaint(full), 0xFFU, 0xFFU}});
    const auto mark = [&](UiNodeId id, double x, double y, std::uint32_t fill) {
        tree_->setPaint(
            id, {.fill = fill, .border = 0xFFFFFFFFU, .radius = kMark / 2.0F, .borderWidth = 2.0F});
        tree_->setStyle(
            id, {.absolute = ui::UiRect{static_cast<float>(x) - (kMark / 2.0F),
                                        static_cast<float>(y) - (kMark / 2.0F), kMark, kMark}});
    };
    mark(padMark_, hsv_.saturation * kPadWidth, (1.0 - hsv_.value) * kPadHeight, paint);
    mark(hueMark_, hsv_.hue * kPadWidth, kHueHeight / 2.0, toPaint(full));
    for (std::size_t i = 0; i < parts_.size(); ++i) {
        parts_[i].set(color_[i]);
    }
}

bool ColorField::handle(const ui::UiEvent& event) {
    using ui::UiEventKind;
    if (!event.id.starts_with(id_)) {
        return false;
    }
    for (std::size_t i = 0; i < parts_.size(); ++i) {
        if (parts_[i].handle(event)) {
            color_[i] = parts_[i].value();
            mixed_ = false;
            follow();
            show();
            return true;
        }
    }
    if (event.id == id_ && event.kind == UiEventKind::Activate) {
        tree_->setPaint(before_, {.fill = toPaint(color_)});
        tree_->openPopup(picker_,
                         {.placement = ui::UiPlacement::Beside, .anchor = button_, .gap = 6});
        return false;
    }
    if (event.kind == UiEventKind::Point) {
        const auto at = std::get<ui::UiPoint>(event.value);
        Hsv next = hsv_;
        if (event.id == id_ + "-pad") {
            next.saturation = at.x;
            next.value = 1.0 - at.y;
        } else if (event.id == id_ + "-hue") {
            next.hue = std::min(static_cast<double>(at.x), 0.9999); // 1 is the red of 0 again.
        } else {
            return false; // Of another field, whose id starts as this one.
        }
        const Color old = color_;
        const bool was = std::exchange(mixed_, false);
        setHsv(next);
        return was || color_ != old;
    }
    if (event.id == id_ + "-hex") {
        const auto typed = fromHex(tree_->describe(hex_)->text);
        Kit(*tree_).setInvalid(hex_, !typed);
        if (event.kind == UiEventKind::FocusChanged && !std::get<bool>(event.value)) {
            show();
        }
        if (event.kind == UiEventKind::ValueChanged && typed &&
            (mixed_ || toHex(*typed) != toHex(color_))) {
            color_ = *typed;
            mixed_ = false;
            follow();
            show();
            return true;
        }
    }
    return false;
}

void ColorField::remove() {
    tree_->remove(picker_);
    tree_->remove(button_);
}

} // namespace kagami::widgets
