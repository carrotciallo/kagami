// SPDX-License-Identifier: Apache-2.0
#include "light_meter.hpp"

#include "kit.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>

namespace kagami::editor {
namespace {

namespace theme = widgets::theme;
namespace ui = render_2d;

constexpr int kStops = 5; ///< To both sides of middle gray.
constexpr float kMiddle = 0.18F;

[[nodiscard]] std::string idOf(int stop) {
    return std::format("meter-{}", stop + kStops);
}

/// sRGB of a gray `stop` stops from the middle, the brightest being white.
[[nodiscard]] std::uint32_t grayOf(int stop) {
    const float part = static_cast<float>(stop + kStops) / static_cast<float>(2 * kStops);
    const auto value = static_cast<std::uint32_t>(std::lround(part * 255.0F));
    return (value << 24U) | (value << 16U) | (value << 8U) | 0xFFU;
}

} // namespace

std::optional<float> stopsAbove(float nits, float ev100) {
    const float relative = nits / (1.2F * std::exp2(ev100)); // As the renderer exposes.
    return relative > 0.0F ? std::optional(std::log2(relative / kMiddle)) : std::nullopt;
}

LightMeter::LightMeter(ui::UiTree& tree, ui::UiNodeId parent) : tree_(&tree) {
    widgets::Kit kit(tree);
    strip_ = kit.add(
        parent,
        {.id = "meter",
         .style = {.gap = 1, .direction = ui::UiDirection::Row, .crossAlign = ui::UiAlign::Center},
         .height = 18});
    for (int stop = -kStops; stop <= kStops; ++stop) {
        kit.add(strip_, {.id = idOf(stop), .width = 12, .height = 14});
    }
    kit.number(strip_, "meter-value", "", theme::kText, 180);
    show(std::nullopt, 0.0F);
}

void LightMeter::show(std::optional<float> nits, float ev100) {
    const auto stops = nits ? stopsAbove(*nits, ev100) : std::nullopt;
    const int marked =
        stops ? static_cast<int>(std::lround(std::clamp(*stops, -1.0F * kStops, 1.0F * kStops)))
              : kStops + 1;
    for (int stop = -kStops; stop <= kStops; ++stop) {
        tree_->setPaint(tree_->find(idOf(stop)),
                        {.fill = grayOf(stop),
                         .border = stop == marked ? theme::kAccent : theme::kEdge,
                         .borderWidth = stop == marked ? 3.0F : 1.0F});
    }
    std::string text;
    if (nits) {
        text = *nits < 100.0F ? std::format(" {:.3g} cd/m²", *nits)
                              : std::format(" {:.0f} cd/m²", *nits);
        text += stops ? std::format("  {:+.1f} EV", *stops) : "";
    }
    tree_->setText(tree_->find("meter-value"), std::move(text));
}

void LightMeter::setShown(bool shown) {
    tree_->setShown(strip_, shown);
}

} // namespace kagami::editor
