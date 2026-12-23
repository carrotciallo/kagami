// SPDX-License-Identifier: Apache-2.0
#include "capture.hpp"

#include "denoiser_dump.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <bit>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <utility>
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

struct Captured {
    std::string telemetry;        ///< Luminance telemetry of the last frame, a JSON object.
    renderer::FrameReadback last; ///< The last frame's readbacks (Accumulated for Converge).
};

/// Renders `frames` frames from a history reset and writes the last one's two PNGs. Moves the
/// world and turns the view as `motion` says; the pan turns only the rendered view
/// (Session::setViewPose), so renderer histories survive. With `dump`, the last kDumpFrames
/// frames also read back the denoiser inputs and are written to it.
[[nodiscard]] Result<Captured> captureOne(agent_mcp::Session& session, runtime::World& world,
                                          const std::filesystem::path& stem,
                                          renderer::Accumulation mode, std::uint32_t frames,
                                          CaptureMotion motion, const DenoiserDump* dump) {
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
    std::uint32_t reconstructed = 0;
    for (std::uint32_t i = 0; i < frames; ++i) {
        if (motion.animate) {
            world.tick();
        }
        session.setViewPose(turn(i), turn(i == 0 ? 0 : i - 1));
        const bool dumped = dump != nullptr && i + kDumpFrames >= frames;
        renderer::Readback readbacks =
            i + 1 == frames ? renderer::Readback::Radiance | renderer::Readback::Display
                            : renderer::Readback::None;
        // The denoiser dump's target: Converge radiance before aerial perspective and fog.
        if (i + 1 == frames && mode == renderer::Accumulation::Converge) {
            readbacks = readbacks | renderer::Readback::Accumulated;
        }
        if (dumped) {
            readbacks = readbacks | renderer::Readback::Radiance | renderer::Readback::Denoiser;
        }
        frame = session.renderView(readbacks, {0, 0}, mode, i == 0);
        if (!frame) {
            return std::unexpected(frame.error());
        }
        reconstructed += static_cast<std::uint32_t>(session.rayReconstructionActive());
        if (dumped) {
            if (auto written = dump->write(i + 1, *frame); !written) {
                return std::unexpected(written.error());
            }
        }
    }
    session.setViewPose(std::nullopt, std::nullopt);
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
    if (mode == renderer::Accumulation::Temporal) {
        logInfo("RR active: {}/{} temporal frames", reconstructed, frames);
    }
    return Captured{.telemetry = std::format(
                        R"({{"frames": {}, "p50_nits": {}, "p95_nits": {}, "p99_nits": {}, )"
                        R"("max_nits": {}, "p99_relative": {}, "overdriven": {}, )"
                        R"("non_finite_pixels": {}}})",
                        frames, stats.p50, stats.p95, stats.p99, stats.max, stats.p99Relative,
                        stats.overdriven, stats.nonFinite),
                    .last = std::move(*frame)};
}

} // namespace

Result<void> captureGallery(agent_mcp::Session& session, runtime::World& world,
                            const std::string& dir, std::string_view scene,
                            std::uint32_t convergeFrames, CaptureMotion motion,
                            std::optional<std::uint32_t> denoiserSeed) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return makeError(ErrorCode::Io, "cannot create " + dir + ": " + error.message());
    }
    session.setExtent(kCaptureExtent);
    const std::filesystem::path base = std::filesystem::path(dir) / scene;
    const auto temporalFrames = [&](const DenoiserDump* dump) {
        // The first Temporal frame resets the history, as a camera cut does.
        return captureOne(session, world, base.string() + ".temporal64",
                          renderer::Accumulation::Temporal, kGalleryTemporalFrames, motion, dump);
    };
    // Skinned models stop where the last Temporal frame shows them, so Converge comes after it. A
    // denoiser dump needs its target first.
    std::optional<Result<Captured>> temporal;
    if (motion.animate && !denoiserSeed) {
        temporal = temporalFrames(nullptr);
    }
    auto converge = captureOne(session, world, base.string() + ".converge",
                               renderer::Accumulation::Converge, convergeFrames, {}, nullptr);
    if (!converge) {
        return std::unexpected(converge.error());
    }
    std::optional<DenoiserDump> dump;
    if (denoiserSeed) {
        auto created = DenoiserDump::create(DumpView{.dir = base.string() + ".dn",
                                                     .scene = std::string(scene),
                                                     .seed = *denoiserSeed,
                                                     .frames = kGalleryTemporalFrames,
                                                     .ev100 = world.camera().ev100,
                                                     .verticalFov = world.camera().verticalFov,
                                                     .panRate = motion.panRate,
                                                     .animate = motion.animate},
                                            std::move(converge->last));
        if (!created) {
            return std::unexpected(created.error());
        }
        dump.emplace(std::move(*created));
    }
    if (!temporal) {
        temporal = temporalFrames(dump ? &*dump : nullptr);
    }
    if (!*temporal) {
        return std::unexpected(temporal->error());
    }
    const std::string json =
        std::format(R"({{"scene": "{}", "width": {}, "height": {}, "ev100": {}, )"
                    R"("converge": {}, "temporal64": {}}})"
                    "\n",
                    scene, kCaptureExtent.width, kCaptureExtent.height, world.camera().ev100,
                    converge->telemetry, (*temporal)->telemetry);
    if (auto written =
            platform::writeFileAtomic(base.string() + ".json", std::as_bytes(std::span(json)));
        !written) {
        return written;
    }
    logInfo("gallery: wrote {}.*", base.string());
    return {};
}

} // namespace kagami::mirror0
