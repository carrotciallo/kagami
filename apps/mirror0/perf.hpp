// SPDX-License-Identifier: Apache-2.0
#pragma once

// A4 performance and memory measurement (docs/prototype.md §4): a dense sphere field in front
// of the room camera, per-pass GPU timestamps and the per-category memory breakdown.

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/world.hpp>

#include <map>
#include <string>
#include <vector>

namespace kagami::mirror0 {

/// A4 at High (docs/rendering.md §12): TAAU to 1440p from at most 1080p internal, with dynamic
/// resolution holding the lighting passes to the share of the 8 ms frame the other passes leave.
inline constexpr platform::Extent kPerfExtent{.width = 2560, .height = 1440};
inline const renderer::Upscaling kPerfUpscaling =
    renderer::Taau{.renderScale = 0.75F, .lightingBudgetMs = 6.5F};

/// Adds 24 spheres of 65,536 triangles each (1.57 M) inside the default camera's frustum.
[[nodiscard]] Result<void> addPerfField(renderer::Renderer& renderer, runtime::AssetLibrary& assets,
                                        runtime::Registry& scene, const Vec3d& origin);

class PerfRecorder {
public:
    /// Called once per rendered frame, with its published timings; ignores the first 60 calls.
    /// Missing timings break the sequence used to measure consecutive frame completions.
    void record(const renderer::GpuStats& stats, double timestampPeriodNs);
    /// Logs the report; fails when the A4 budgets are exceeded. The 2 GB memory budget applies on
    /// every adapter, the frame budget only on the reference GPU.
    [[nodiscard]] Result<void> report(const renderer::GpuStats& last,
                                      const rhi::AdapterInfo& adapter) const;

private:
    struct FrameSample {
        double spanMs = 0.0;
        std::uint64_t end = 0;
        std::uint32_t sequence = 0;
    };
    std::vector<FrameSample> frames_;
    std::map<std::string, std::vector<double>, std::less<>> passMs_;
    double timestampPeriodNs_ = 0.0;
    std::uint32_t seen_ = 0;
};

} // namespace kagami::mirror0
