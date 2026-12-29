// SPDX-License-Identifier: Apache-2.0
#include "frame_statistics.hpp"

#include "kit.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

namespace kagami::app {
namespace {

namespace theme = widgets::theme;
using widgets::Kit;

constexpr std::size_t kFrames = 120;
constexpr float kRefresh = 0.25F; ///< Seconds; numbers that change with each frame cannot be read.

std::string mebibytes(std::uint64_t bytes) {
    return std::format("{:.1f}", static_cast<double>(bytes) / (1024.0 * 1024.0));
}

} // namespace

FrameStatistics::FrameStatistics(render_2d::UiTree& tree, render_2d::UiNodeId parent,
                                 const std::string& id, std::string title, bool chinese)
    : chinese_(chinese),
      content_(Kit(tree).add(
          parent, {.id = id + "-content", .style = {.padding = 8, .gap = 8, .grow = 1}})),
      graph_(tree, content_,
             {.id = id + "-times",
              .title = std::move(title),
              .unit = "ms",
              .decimals = 2,
              .series = {{.title = std::string(say("Time", "时间")), .color = theme::kAccent}},
              .samples = kFrames}),
      filter_(tree, content_, id + "-filter", std::string(say("Filter by name", "按名称筛选"))),
      table_(
          tree,
          Kit(tree).add(content_,
                        {.id = id + "-table", .style = {.grow = 1, .minHeight = 120}, .height = 1}),
          {.id = id + "-row",
           .columns = {{}, {.width = 170, .number = true}},
           .header = false,
           .tree = true}) {}

void FrameStatistics::push(float milliseconds) {
    frameMs_.push_back(milliseconds);
    if (frameMs_.size() > kFrames) {
        frameMs_.erase(frameMs_.begin());
    }
    graph_.push(std::array{milliseconds});
}

bool FrameStatistics::handle(const render_2d::UiEvent& event) {
    const bool filtered = filter_.handle(event);
    stale_ = filtered || stale_;
    // Only its folds and its selection, which it keeps itself.
    return table_.handle(event).has_value() || filtered;
}

bool FrameStatistics::update(const renderer::GpuStats& stats, double timestampPeriodNs,
                             float seconds) {
    shownFor_ += seconds;
    if (std::exchange(stale_, false) || shownFor_ >= kRefresh) {
        shownFor_ = 0.0F;
        showRows(stats, timestampPeriodNs);
    }
    const bool lines = graph_.update();
    return table_.update() || lines;
}

void FrameStatistics::addSection(Section section, std::string_view title) {
    nextKey_ = std::uint64_t{std::to_underlying(section)} << 32U;
    rows_.push_back({.key = nextKey_, .cells = {std::string(title), ""}});
}

void FrameStatistics::addRow(std::string_view name, std::string value) {
    ++nextKey_; // A name keeps its key whatever the filter leaves out.
    if (name.contains(filter_.text())) {
        rows_.push_back(
            {.key = nextKey_, .cells = {std::string(name), std::move(value)}, .level = 1});
    }
}

std::string FrameStatistics::share(std::uint64_t used, std::uint64_t whole) const {
    return std::format("{}{}{}", mebibytes(used), say(" of ", " / "), mebibytes(whole));
}

void FrameStatistics::addResidency(std::string_view name,
                                   const renderer::GpuStats::Residency& residency) {
    addRow(name, share(residency.residentBytes, residency.wantedBytes));
    addRow(std::format("{}{}", name, say(": missing", "：缺少")),
           std::format("{}", residency.missing));
    addRow(std::format("{}{}", name, say(": evicted", "：已换出")),
           std::format("{}", residency.evicted));
    addRow(std::format("{}{}", name, say(": failed", "：分配失败")),
           std::format("{}", residency.failedAllocations));
}

void FrameStatistics::showRows(const renderer::GpuStats& stats, double timestampPeriodNs) {
    rows_.clear();
    addSection(Section::Frame, say("Frame", "帧"));
    addRow(chinese_ ? std::format("最近 {} 帧中最慢", kFrames)
                    : std::format("Slowest of {} frames", kFrames),
           std::format("{:.2f} ms", frameMs_.empty() ? 0.0F : std::ranges::max(frameMs_)));
    addRow(say("Internal resolution", "内部分辨率"),
           std::format("{} x {}", stats.internalExtent.width, stats.internalExtent.height));
    addRow("EV100", std::format("{:.2f}", stats.ev100));
    addRow(say("Triangles submitted", "提交的三角形"), std::format("{}", stats.triangles));
    addRow(say("Meshlets drawn", "绘制的 meshlet"), std::format("{}", stats.drawnMeshlets));

    addSection(Section::Passes, say("GPU passes, ms", "GPU 各阶段，ms"));
    for (const rg::PassTiming& pass : stats.passes) {
        addRow(pass.name, std::format("{:.3f}", static_cast<double>(pass.end - pass.begin) *
                                                    timestampPeriodNs * 1e-6));
    }

    addSection(Section::Memory, say("GPU memory, MiB", "GPU 内存，MiB"));
    for (std::size_t i = 0; i < rhi::kMemoryCategoryCount; ++i) {
        const rhi::MemoryCategoryStats& category = stats.memory.categories.at(i);
        addRow(rhi::toString(static_cast<rhi::MemoryCategory>(i)),
               share(category.used, category.budget));
    }
    addRow(say("Device-local (driver)", "显存（驱动统计）"),
           share(stats.memory.deviceLocalUsage, stats.memory.deviceLocalBudget));

    addSection(Section::Streaming, say("Streaming, MiB", "流式加载，MiB"));
    addResidency(say("Textures", "贴图"), stats.textures);
    addResidency(say("Geometry", "几何"), stats.geometry);
    addResidency(say("Acceleration structures", "加速结构"), stats.accelerationStructures);
    table_.setRows(std::exchange(rows_, {}));
}

} // namespace kagami::app
