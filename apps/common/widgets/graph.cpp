// SPDX-License-Identifier: Apache-2.0
#include "graph.hpp"

#include "kit.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiNodeId;

namespace {

constexpr float kNone = std::numeric_limits<float>::quiet_NaN();

/// The next number above that is 1, 2 or 5 times a power of ten.
float roundUp(float value) {
    if (value <= 0.0F) {
        return 1.0F;
    }
    const float unit = std::pow(10.0F, std::floor(std::log10(value)));
    for (const float step : {1.0F, 2.0F, 5.0F}) {
        if (value <= step * unit) {
            return step * unit;
        }
    }
    return 10.0F * unit;
}

} // namespace

Graph::Graph(ui::UiTree& tree, UiNodeId parent, Desc desc)
    : tree_(&tree), desc_(std::move(desc)),
      samples_(desc_.series.size(), std::vector<float>(desc_.samples, kNone)) {
    KAGAMI_ASSERT(desc_.samples > 1, "a graph needs two samples for a line");
    Kit kit(tree);
    const auto frame = kit.add(parent, {.id = desc_.id, .style = {.gap = 4}});
    const auto head = kit.add(
        frame, {.id = desc_.id + "-head",
                .style = {.gap = 6, .direction = UiDirection::Row, .crossAlign = UiAlign::Center}});
    kit.text(head, desc_.id + "-title", desc_.title);
    // Not on the plot, where a line at that height would cross it.
    top_ = kit.text(head, desc_.id + "-top", "", theme::kSecondary);
    kit.spacer(head, desc_.id + "-space");
    for (std::size_t i = 0; i < desc_.series.size(); ++i) {
        const std::string id = std::format("{}-{}", desc_.id, i);
        kit.add(head, {.id = id + "-color",
                       .width = 8,
                       .height = 8,
                       .paint = {.fill = desc_.series[i].color, .radius = 2.0F}});
        kit.text(head, id + "-title", desc_.series[i].title, theme::kSecondary);
        // Of one width, or the head would jump with each value.
        values_.push_back(kit.add(head, {.kind = ui::UiKind::Text,
                                         .id = id + "-value",
                                         .width = 56,
                                         .textStyle = {theme::kPrimary, theme::kNumberFont},
                                         .font = tree.numberFont(),
                                         .maxLines = 1,
                                         .textAlign = ui::TextAlign::End}));
    }
    plot_ = kit.add(frame, {.id = desc_.id + "-plot",
                            .height = desc_.height,
                            .paint = {.fill = theme::kField, .radius = theme::kRadius}});
}

void Graph::push(std::span<const float> values) {
    KAGAMI_ASSERT(values.size() == samples_.size(), "a graph needs a value for each series");
    for (std::size_t i = 0; i < values.size(); ++i) {
        std::ranges::rotate(samples_[i], samples_[i].begin() + 1);
        samples_[i].back() = values[i];
    }
    stale_ = true;
}

void Graph::showLines() {
    float most = 0.0F;
    for (const auto& series : samples_) {
        for (const float sample : series) {
            most = std::fmax(most, sample);
        }
    }
    const float top = roundUp(most);
    tree_->setText(top_, std::format("0 to {:g} {}", top, desc_.unit));
    std::vector<ui::UiPlot> plots{{.values = {0.5F, 0.5F}, .color = theme::kEdge}};
    for (std::size_t i = 0; i < samples_.size(); ++i) {
        std::vector<float> line = samples_[i];
        for (float& sample : line) {
            sample /= top;
        }
        std::vector<float> dot(over_ ? line.size() : 0, kNone);
        if (over_) {
            dot[*over_] = line[*over_];
        }
        const std::uint32_t color = desc_.series[i].color;
        plots.push_back({.values = std::move(line), .color = color, .width = 1.25F});
        plots.push_back({.values = std::move(dot), .color = color, .width = 6.0F});
    }
    tree_->setPlots(plot_, std::move(plots));
}

void Graph::showValues() {
    for (std::size_t i = 0; i < samples_.size(); ++i) {
        const float sample = over_ ? samples_[i][*over_] : samples_[i].back();
        tree_->setText(values_[i], std::isnan(sample) ? "-"
                                                      : std::format("{:.{}f} {}", sample,
                                                                    desc_.decimals, desc_.unit));
    }
}

bool Graph::update() {
    std::optional<std::size_t> over;
    const auto at = tree_->pointerIn(plot_);
    if (at && tree_->hovered() == plot_) {
        const auto last = static_cast<float>(desc_.samples - 1);
        over = static_cast<std::size_t>(std::lround(std::clamp(at->x, 0.0F, 1.0F) * last));
    }
    if (over == over_ && !stale_) {
        return false;
    }
    over_ = over;
    stale_ = false;
    showLines();
    showValues();
    return true;
}

} // namespace kagami::widgets
