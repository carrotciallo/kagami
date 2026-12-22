// SPDX-License-Identifier: Apache-2.0
#include "debug_panel.hpp"

#include <algorithm>
#include <format>
#include <iterator>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::mirror0 {
namespace {

using Row = render_2d::DebugOverlay::Row;

[[nodiscard]] std::string mebibytes(std::uint64_t bytes) {
    return std::format("{:.1f}", static_cast<double>(bytes) / (1024.0 * 1024.0));
}

void addResidency(std::vector<Row>& rows, std::string_view name,
                  const renderer::GpuStats::Residency& r) {
    rows.push_back({.name = std::string(name),
                    .value = std::format("{} of {} MiB", mebibytes(r.residentBytes),
                                         mebibytes(r.wantedBytes))});
    rows.push_back({.name = "  missing, evicted, failed",
                    .value = std::format("{}, {}, {}", r.missing, r.evicted, r.failedAllocations)});
}

} // namespace

Result<std::unique_ptr<DebugPanel>> DebugPanel::create(rhi::Device& device,
                                                       std::string_view shaders) {
    auto overlay = render_2d::DebugOverlay::create(device, shaders);
    if (!overlay) {
        return std::unexpected(overlay.error());
    }
    return std::unique_ptr<DebugPanel>(new DebugPanel(std::move(*overlay)));
}

bool DebugPanel::handle(const platform::WindowEvent& event) {
    const auto* key = std::get_if<platform::KeyEvent>(&event.payload);
    if (key != nullptr && key->key == platform::KeyCode::F3) {
        visible_ = visible_ != key->pressed;
        return true;
    }
    return overlay_->push(event.payload);
}

renderer::OverlayRecorder DebugPanel::build(const renderer::GpuStats& stats,
                                            double timestampPeriodNs,
                                            platform::ResizeEvent viewport, std::uint64_t nowNs) {
    const float seconds = lastNs_ == 0 ? 0.0F : static_cast<float>(nowNs - lastNs_) * 1e-9F;
    lastNs_ = nowNs;
    std::ranges::rotate(frameMs_, std::next(frameMs_.begin()));
    frameMs_.back() = seconds * 1e3F;
    overlay_->begin(viewport, seconds);
    if (visible_) {
        if (overlay_->beginWindow("Mirror-0", 420.0F, 640.0F)) {
            frame(stats);
            passes(stats, timestampPeriodNs);
            memory(stats);
        }
        overlay_->endWindow();
    }
    return {.record =
                [](void* context, rg::RenderGraph& graph, rg::TextureId target,
                   platform::Extent extent) {
                    return static_cast<render_2d::DebugOverlay*>(context)->record(
                        graph, target, extent, rhi::LoadOp::Clear);
                },
            .context = overlay_.get()};
}

void DebugPanel::frame(const renderer::GpuStats& stats) {
    const float worst = std::ranges::max(frameMs_);
    overlay_->plot(std::format("frame {:.2f} ms, worst {:.2f} ms", frameMs_.back(), worst).c_str(),
                   frameMs_, worst);
    const std::array rows{
        Row{.name = "Internal resolution",
            .value =
                std::format("{} x {}", stats.internalExtent.width, stats.internalExtent.height)},
        Row{.name = "EV100", .value = std::format("{:.2f}", stats.ev100)},
        Row{.name = "Triangles submitted", .value = std::format("{}", stats.triangles)},
        Row{.name = "Meshlets drawn", .value = std::format("{}", stats.drawnMeshlets)}};
    overlay_->table("frame", rows);
}

void DebugPanel::passes(const renderer::GpuStats& stats, double timestampPeriodNs) {
    if (!overlay_->section("GPU passes, ms")) {
        return;
    }
    overlay_->input("Filter by name", filter_);
    const std::string_view filter(filter_.data());
    std::vector<Row> rows;
    rows.reserve(stats.passes.size());
    for (const rg::PassTiming& pass : stats.passes) {
        if (pass.name.contains(filter)) {
            rows.push_back(
                {.name = std::string(pass.name),
                 .value = std::format("{:.3f}", static_cast<double>(pass.end - pass.begin) *
                                                    timestampPeriodNs * 1e-6)});
        }
    }
    overlay_->table("passes", rows);
}

void DebugPanel::memory(const renderer::GpuStats& stats) {
    if (overlay_->section("GPU memory, MiB")) {
        std::vector<Row> rows;
        rows.reserve(rhi::kMemoryCategoryCount + 1);
        for (std::size_t c = 0; c < rhi::kMemoryCategoryCount; ++c) {
            const rhi::MemoryCategoryStats& category = stats.memory.categories.at(c);
            rows.push_back({.name = std::string(rhi::toString(static_cast<rhi::MemoryCategory>(c))),
                            .value = std::format("{} of {}", mebibytes(category.used),
                                                 mebibytes(category.budget))});
        }
        rows.push_back({.name = "Device-local (driver)",
                        .value = std::format("{} of {}", mebibytes(stats.memory.deviceLocalUsage),
                                             mebibytes(stats.memory.deviceLocalBudget))});
        overlay_->table("memory", rows);
    }
    if (overlay_->section("Streaming")) {
        std::vector<Row> rows;
        addResidency(rows, "Textures", stats.textures);
        addResidency(rows, "Geometry", stats.geometry);
        addResidency(rows, "Acceleration structures", stats.accelerationStructures);
        overlay_->table("streaming", rows);
    }
}

} // namespace kagami::mirror0
