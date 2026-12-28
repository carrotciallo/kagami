// SPDX-License-Identifier: Apache-2.0
#include "debug_panel.hpp"

#include "kit.hpp"

#include <kagami/core/log.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <utility>
#include <variant>

namespace kagami::mirror0 {
namespace {

namespace ui = render_2d;
namespace theme = widgets::theme;
using widgets::Kit;

constexpr std::string_view kPanel = "statistics";
constexpr std::uint32_t kNodes = 2048; ///< For a table as high as a window of 4K.
constexpr std::size_t kFrames = 120;
constexpr float kRefresh = 0.25F; ///< Seconds; numbers that change with each frame cannot be read.

widgets::DockLayout floating() {
    widgets::DockLayout layout;
    layout.dock(std::string(kPanel), widgets::DockFloat{.rect = {16, 16, 400, 640}});
    return layout;
}

std::string mebibytes(std::uint64_t bytes) {
    return std::format("{:.1f}", static_cast<double>(bytes) / (1024.0 * 1024.0));
}

} // namespace

DebugPanel::DebugPanel(const ui::FontLibrary& fonts, std::span<const ui::FontId> chain,
                       ui::FontId numbers)
    : tree_(fonts, chain, kNodes, numbers), root_(Kit(tree_).add({}, {.id = "root"})),
      dock_(tree_, root_, "debug", {{.id = std::string(kPanel), .title = "Mirror-0"}}, floating()),
      content_(addContent()), graph_(tree_, content_,
                                     {.id = "frame-times",
                                      .title = "Frame",
                                      .unit = "ms",
                                      .decimals = 2,
                                      .series = {{.title = "Time", .color = theme::kAccent}},
                                      .samples = kFrames}),
      filter_(tree_, content_, "filter", "Filter by name"),
      table_(
          tree_,
          Kit(tree_).add(
              content_, {.id = "table-frame", .style = {.grow = 1, .minHeight = 120}, .height = 1}),
          {.id = "numbers",
           .columns = {{}, {.width = 170, .number = true}},
           .header = false,
           .tree = true}) {
    tree_.setPointerFocusRing(false);
    dock_.setOpen(kPanel, false);
    // KagamiCheckStrip.cmake looks for this text.
    logInfo("mirror0: F3 shows the debug panel");
}

ui::UiNodeId DebugPanel::addContent() {
    return Kit(tree_).add(dock_.body(kPanel),
                          {.id = "content", .style = {.padding = 8, .gap = 8, .grow = 1}});
}

bool DebugPanel::visible() const {
    return dock_.layout().isOpen(kPanel);
}

bool DebugPanel::route(const platform::WindowEventPayload& event) {
    const auto* key = std::get_if<platform::KeyEvent>(&event);
    if (key != nullptr && key->key == platform::KeyCode::F3) {
        if (key->pressed) {
            dock_.setOpen(kPanel, !visible());
            stale_ = true;
        }
        return true;
    }
    if (tree_.route(event)) {
        return true;
    }
    // Presses and the wheel do not reach the camera through the panel; releases do, for a look that
    // started over the scene.
    const auto* button = std::get_if<platform::MouseButtonEvent>(&event);
    const bool acts = (button != nullptr && button->pressed) ||
                      std::holds_alternative<platform::ScrollEvent>(event);
    return acts && visible() && tree_.hovered().isValid() && tree_.hovered() != root_ &&
           !dock_.overCenter();
}

void DebugPanel::handleEvents() {
    for (const ui::UiEvent& event : tree_.takeEvents()) {
        if (dock_.handle(event)) {
            continue;
        }
        stale_ = filter_.handle(event) || stale_;
        (void)table_.handle(event); // Only its folds and its selection, which it keeps itself.
    }
}

bool DebugPanel::update(const renderer::GpuStats& stats, double timestampPeriodNs,
                        platform::ResizeEvent viewport, float seconds) {
    frameMs_.push_back(seconds * 1e3F);
    if (frameMs_.size() > kFrames) {
        frameMs_.erase(frameMs_.begin());
    }
    graph_.push(std::array{frameMs_.back()});
    handleEvents();
    const bool shown = visible();
    if (shown) {
        shownFor_ += seconds;
        if (std::exchange(stale_, false) || shownFor_ >= kRefresh) {
            shownFor_ = 0.0F;
            showRows(stats, timestampPeriodNs);
        }
        graph_.update();
        table_.update();
    }
    dock_.update({0, 0, static_cast<float>(viewport.width / viewport.scale),
                  static_cast<float>(viewport.height / viewport.scale)});
    tree_.advance(seconds);
    tree_.layout(viewport);
    return shown;
}

void DebugPanel::addSection(Section section, std::string title) {
    nextKey_ = std::uint64_t{std::to_underlying(section)} << 32U;
    rows_.push_back({.key = nextKey_, .cells = {std::move(title), ""}});
}

void DebugPanel::addRow(std::string_view name, std::string value) {
    ++nextKey_; // A name keeps its key whatever the filter leaves out.
    if (name.contains(filter_.text())) {
        rows_.push_back(
            {.key = nextKey_, .cells = {std::string(name), std::move(value)}, .level = 1});
    }
}

void DebugPanel::addResidency(std::string_view name,
                              const renderer::GpuStats::Residency& residency) {
    addRow(name, std::format("{} of {}", mebibytes(residency.residentBytes),
                             mebibytes(residency.wantedBytes)));
    addRow(std::format("{}: missing", name), std::format("{}", residency.missing));
    addRow(std::format("{}: evicted", name), std::format("{}", residency.evicted));
    addRow(std::format("{}: failed", name), std::format("{}", residency.failedAllocations));
}

void DebugPanel::showRows(const renderer::GpuStats& stats, double timestampPeriodNs) {
    rows_.clear();
    addSection(Section::Frame, "Frame");
    addRow(std::format("Slowest of {} frames", kFrames),
           std::format("{:.2f} ms", std::ranges::max(frameMs_)));
    addRow("Internal resolution",
           std::format("{} x {}", stats.internalExtent.width, stats.internalExtent.height));
    addRow("EV100", std::format("{:.2f}", stats.ev100));
    addRow("Triangles submitted", std::format("{}", stats.triangles));
    addRow("Meshlets drawn", std::format("{}", stats.drawnMeshlets));

    addSection(Section::Passes, "GPU passes, ms");
    for (const rg::PassTiming& pass : stats.passes) {
        addRow(pass.name, std::format("{:.3f}", static_cast<double>(pass.end - pass.begin) *
                                                    timestampPeriodNs * 1e-6));
    }

    addSection(Section::Memory, "GPU memory, MiB");
    for (std::size_t i = 0; i < rhi::kMemoryCategoryCount; ++i) {
        const rhi::MemoryCategoryStats& category = stats.memory.categories.at(i);
        addRow(rhi::toString(static_cast<rhi::MemoryCategory>(i)),
               std::format("{} of {}", mebibytes(category.used), mebibytes(category.budget)));
    }
    addRow("Device-local (driver)",
           std::format("{} of {}", mebibytes(stats.memory.deviceLocalUsage),
                       mebibytes(stats.memory.deviceLocalBudget)));

    addSection(Section::Streaming, "Streaming, MiB");
    addResidency("Textures", stats.textures);
    addResidency("Geometry", stats.geometry);
    addResidency("Acceleration structures", stats.accelerationStructures);
    table_.setRows(std::exchange(rows_, {}));
}

} // namespace kagami::mirror0
