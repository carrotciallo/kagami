// SPDX-License-Identifier: Apache-2.0
#pragma once

// Performance and memory measurement: A4 (docs/prototype.md §4), a dense sphere field in front
// of the room camera, and G-budget (docs/geometry.md §2), a camera path replayed through a scene;
// per-pass GPU timestamps and the per-category memory breakdown.

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::mirror0 {

/// Both measurements upscale (TAAU) to 1440p from at most 1080p internal.
inline constexpr platform::Extent kPerfExtent{.width = 2560, .height = 1440};
inline constexpr float kPerfScale = 0.75F;

/// The least mean render scale (Taau::renderScale) at which an adapter must hold a frame budget.
struct ScaleFloor {
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    double scale = 0.0;
};
inline constexpr std::uint32_t kAmd = 0x1002;
inline constexpr std::uint32_t kNavi31 = 0x744C; ///< RX 7900 XT / XTX.
inline constexpr std::uint32_t kNvidia = 0x10DE;
inline constexpr std::uint32_t kL4 = 0x27B8;

/// The budgets PerfRecorder::report() checks. Dynamic resolution holds the frame budget on every
/// adapter, so an adapter's speed shows in the render scale it needs. `floors` records that scale,
/// less a margin, for the adapters measured so far: a slower renderer fails there.
struct PerfGate {
    std::string_view name;
    double frameBudgetMs = 0.0;
    double framePercentile = 0.5; ///< Of the GPU frame times the frame budget applies to.
    float controllerMs = 0.0F;    ///< Taau::frameBudgetMs: the budget less spread and queue gaps.
    double memoryBudgetBytes = 0.0;
    std::uint32_t minTriangles = 0;
    std::span<const ScaleFloor> floors;
};
/// docs/rendering.md §12, at High.
inline constexpr std::array kA4Floors{
    ScaleFloor{.vendorId = kAmd, .deviceId = kNavi31, .scale = 0.54}};
inline constexpr PerfGate kA4Gate{.name = "A4",
                                  .frameBudgetMs = 8.0,
                                  .framePercentile = 0.5,
                                  .controllerMs = 7.7F,
                                  .memoryBudgetBytes = 2.0 * 1024.0 * 1024.0 * 1024.0,
                                  .minTriangles = 1'500'000,
                                  .floors = kA4Floors};
/// docs/geometry.md §2.
inline constexpr std::array kGBudgetFloors{
    ScaleFloor{.vendorId = kAmd, .deviceId = kNavi31, .scale = 0.60},
    ScaleFloor{.vendorId = kNvidia, .deviceId = kL4, .scale = 0.50}}; // the least there is
inline constexpr PerfGate kGBudgetGate{.name = "G-budget",
                                       .frameBudgetMs = 16.6,
                                       .framePercentile = 0.95,
                                       .controllerMs = 14.25F,
                                       .memoryBudgetBytes = 7.5 * 1024.0 * 1024.0 * 1024.0,
                                       .floors = kGBudgetFloors};

/// Path `name` of `file` (runtime::readCameraPath), moved by `origin`.
[[nodiscard]] Result<std::vector<runtime::Camera>>
loadCameraPath(const std::filesystem::path& file, std::string_view name, const Vec3d& origin);

/// Adds 24 spheres of 65,536 triangles each (1.57 M) inside the default camera's frustum.
[[nodiscard]] Result<void> addPerfField(renderer::Renderer& renderer, runtime::AssetLibrary& assets,
                                        runtime::Registry& scene, const Vec3d& origin);

class PerfRecorder {
public:
    /// Called once per rendered frame, with its published timings; ignores the first 60 calls.
    /// Missing timings break the sequence used to measure consecutive frame completions.
    void record(const renderer::GpuStats& stats, double timestampPeriodNs);
    /// Logs the report; fails when `gate`'s budgets are exceeded or the adapter's scale floor is
    /// missed. On an adapter without a floor, missing the frame budget at the lowest render scale
    /// is reported as below the target instead. `dynamic` false: the frames ran at a fixed scale,
    /// so only the memory budget applies.
    [[nodiscard]] Result<void> report(const renderer::GpuStats& last,
                                      const rhi::AdapterInfo& adapter, const PerfGate& gate,
                                      bool dynamic = true) const;

private:
    struct FrameSample {
        double spanMs = 0.0;
        std::uint64_t end = 0;
        std::uint32_t sequence = 0;
        double scale = 0.0; ///< Internal over output width.
    };
    std::vector<FrameSample> frames_;
    std::map<std::string, std::vector<double>, std::less<>> passMs_;
    rhi::MemoryStats peak_; ///< Largest usage per category and heap over the timed frames.
    double timestampPeriodNs_ = 0.0;
    std::uint32_t seen_ = 0;
};

} // namespace kagami::mirror0
