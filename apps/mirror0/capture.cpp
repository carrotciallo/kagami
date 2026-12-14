// SPDX-License-Identifier: Apache-2.0
#include "capture.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <bit>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <span>
#include <vector>

namespace kagami::mirror0 {
namespace {

[[nodiscard]] Result<void> writePng(const std::string& path, std::uint32_t width,
                                    std::uint32_t height, std::span<const std::uint8_t> rgba) {
    auto png = agent_mcp::encodePng(width, height, rgba);
    if (!png) {
        return std::unexpected(png.error());
    }
    return platform::writeFileAtomic(path, *png);
}

/// Renders `frames` frames from a history reset and writes the last one's two PNGs; returns its
/// luminance telemetry as a JSON object. A non-null `animated` world runs one simulation tick
/// before each frame.
[[nodiscard]] Result<std::string> captureOne(agent_mcp::Session& session, float ev100,
                                             const std::filesystem::path& stem,
                                             renderer::Accumulation mode, std::uint32_t frames,
                                             runtime::World* animated) {
    Result<renderer::FrameReadback> frame;
    for (std::uint32_t i = 0; i < frames; ++i) {
        if (animated != nullptr) {
            animated->tick();
        }
        const renderer::Readback readbacks =
            i + 1 == frames ? renderer::Readback::Radiance | renderer::Readback::Display
                            : renderer::Readback::None;
        frame = session.renderView(readbacks, {0, 0}, mode, i == 0);
        if (!frame) {
            return std::unexpected(frame.error());
        }
    }
    // An SDR display word packs R | G << 8 | B << 16 | A << 24, which is RGBA8 in memory on the
    // little-endian hosts Kagami supports.
    static_assert(std::endian::native == std::endian::little);
    std::vector<std::uint8_t> sdr(frame->display.size() * 4);
    std::memcpy(sdr.data(), frame->display.data(), sdr.size());
    if (auto written = writePng(stem.string() + ".sdr.png", frame->width, frame->height, sdr);
        !written) {
        return std::unexpected(written.error());
    }
    const std::vector<std::uint8_t> falseColor = agent_mcp::falseColor(frame->radiance, ev100);
    if (auto written =
            writePng(stem.string() + ".false_color.png", frame->width, frame->height, falseColor);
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

Result<void> captureGallery(agent_mcp::Session& session, float ev100, const std::string& dir,
                            std::string_view scene, std::uint32_t convergeFrames,
                            runtime::World* animated) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return makeError(ErrorCode::Io, "cannot create " + dir + ": " + error.message());
    }
    session.setExtent(kCaptureExtent);
    // Native-resolution TAA: NoUpscale frames carry no jitter, so they would show no
    // anti-aliasing. Converge frames ignore upscaling.
    session.setUpscaling(renderer::Taau{.renderScale = 1.0F});
    const std::filesystem::path base = std::filesystem::path(dir) / scene;
    auto converge = captureOne(session, ev100, base.string() + ".converge",
                               renderer::Accumulation::Converge, convergeFrames, nullptr);
    if (!converge) {
        return std::unexpected(converge.error());
    }
    // The first Temporal frame resets the history, as a camera cut does.
    auto temporal = captureOne(session, ev100, base.string() + ".temporal64",
                               renderer::Accumulation::Temporal, kGalleryTemporalFrames, animated);
    if (!temporal) {
        return std::unexpected(temporal.error());
    }
    const std::string json = std::format(
        R"({{"scene": "{}", "width": {}, "height": {}, "ev100": {}, )"
        R"("converge": {}, "temporal64": {}}})"
        "\n",
        scene, kCaptureExtent.width, kCaptureExtent.height, ev100, *converge, *temporal);
    if (auto written =
            platform::writeFileAtomic(base.string() + ".json", std::as_bytes(std::span(json)));
        !written) {
        return written;
    }
    logInfo("gallery: wrote {}.*", base.string());
    return {};
}

} // namespace kagami::mirror0
