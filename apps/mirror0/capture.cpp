// SPDX-License-Identifier: Apache-2.0
#include "capture.hpp"

#include "physics_tick.hpp"
#include "png.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <cstddef>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace kagami::mirror0 {
namespace {

/// Renders `frames` frames from a history reset and writes the last one's two PNGs. Moves the
/// world and turns the view as `motion` says; the pan turns only the rendered view
/// (Session::setViewPose), so renderer histories survive. Returns the luminance telemetry of the
/// last frame, a JSON object.
[[nodiscard]] Result<std::string> captureOne(agent_mcp::Session& session, runtime::World& world,
                                             const std::filesystem::path& stem,
                                             renderer::Accumulation mode, std::uint32_t frames,
                                             CaptureMotion motion) {
    // Frame i is (frames - 1 - i) ticks before the scene camera's pose.
    const auto turn = [&](std::uint32_t i) {
        const float ticksBefore = static_cast<float>(frames) - static_cast<float>(i + 1);
        const Quat yaw = quatFromAxisAngle(Vec3{0.0F, 1.0F, 0.0F},
                                           -motion.panRate * ticksBefore /
                                               static_cast<float>(runtime::World::kTicksPerSecond));
        return agent_mcp::Session::ViewPose{.position = world.camera().position,
                                            .rotation = normalize(yaw * world.camera().rotation)};
    };
    const float ev100 = world.camera().ev100;
    Result<renderer::FrameReadback> frame;
    for (std::uint32_t i = 0; i < frames; ++i) {
        if (motion.animate) {
            if (auto ticked = app::tickChecked(world); !ticked) {
                return std::unexpected(ticked.error());
            }
        }
        session.setViewPose(turn(i), turn(i == 0 ? 0 : i - 1));
        const renderer::Readback readbacks =
            i + 1 == frames ? renderer::Readback::Radiance | renderer::Readback::Display
                            : renderer::Readback::None;
        frame = session.renderView(readbacks, {0, 0}, mode, i == 0);
        if (!frame) {
            return std::unexpected(frame.error());
        }
    }
    session.setViewPose(std::nullopt, std::nullopt);
    if (auto written = app::writeDisplay(stem.string() + ".sdr.png", *frame); !written) {
        return std::unexpected(written.error());
    }
    const std::vector<std::uint8_t> falseColor = agent_mcp::falseColor(frame->radiance, ev100);
    if (auto written = app::writePng(stem.string() + ".false_color.png", frame->width,
                                     frame->height, falseColor);
        !written) {
        return std::unexpected(written.error());
    }
    const agent_mcp::LuminanceStats stats = agent_mcp::luminanceStats(frame->radiance, ev100);
    return std::format(R"({{"frames": {}, "p50_nits": {}, "p95_nits": {}, "p99_nits": {}, )"
                       R"("max_nits": {}, "p99_relative": {}, "overdriven": {}, )"
                       R"("non_finite_pixels": {}}})",
                       frames, stats.p50, stats.p95, stats.p99, stats.max, stats.p99Relative,
                       stats.overdriven, stats.nonFinite);
}

} // namespace

Result<void> captureGallery(agent_mcp::Session& session, runtime::World& world,
                            const std::string& dir, std::string_view scene,
                            std::uint32_t convergeFrames, CaptureMotion motion) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return makeError(ErrorCode::Io, "cannot create " + dir + ": " + error.message());
    }
    session.setExtent(kCaptureExtent);
    const std::filesystem::path base = std::filesystem::path(dir) / scene;
    const auto temporalFrames = [&] {
        // The first Temporal frame resets the history, as a camera cut does.
        return captureOne(session, world, base.string() + ".temporal64",
                          renderer::Accumulation::Temporal, kGalleryTemporalFrames, motion);
    };
    // Skinned models stop where the last Temporal frame shows them, so Converge comes after it.
    const auto temporal = temporalFrames();
    if (!temporal) {
        return std::unexpected(temporal.error());
    }
    const auto converge = captureOne(session, world, base.string() + ".converge",
                                     renderer::Accumulation::Converge, convergeFrames, {});
    if (!converge) {
        return std::unexpected(converge.error());
    }
    const std::string json =
        std::format(R"({{"scene": "{}", "width": {}, "height": {}, "ev100": {}, )"
                    R"("converge": {}, "temporal64": {}}})"
                    "\n",
                    scene, kCaptureExtent.width, kCaptureExtent.height, world.camera().ev100,
                    *converge, *temporal);
    if (auto written =
            platform::writeFileAtomic(base.string() + ".json", std::as_bytes(std::span(json)));
        !written) {
        return written;
    }
    logInfo("gallery: wrote {}.*", base.string());
    return {};
}

} // namespace kagami::mirror0
