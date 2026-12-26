// SPDX-License-Identifier: Apache-2.0
#include "sequence.hpp"

#include "capture.hpp"
#include "exr.hpp"
#include "percentile.hpp"
#include "png.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <locale>
#include <sstream>
#include <utility>

namespace kagami::mirror0 {
namespace {

void startShot(agent_mcp::Session& session, const runtime::CameraTrack::Shot& shot,
               const SequencePost& defaults) {
    const runtime::CameraTrack::Post& post = shot.post;
    session.setPost(post.bloom.value_or(defaults.bloom), post.flare.value_or(defaults.flare),
                    post.glare.value_or(defaults.glare), post.vignette.value_or(defaults.vignette));
    session.setLook(post.look.value_or(defaults.look));
    session.setViewSun(shot.sun.transform([](const runtime::CameraTrack::Sun& sun) {
        const Vec3& color = sun.light.color;
        return agent_mcp::Session::ViewSun{.rotation = sun.rotation,
                                           .intensity = sun.light.intensity,
                                           .color = {color.x, color.y, color.z},
                                           .angularRadius = sun.light.angularRadius};
    }));
}

// The images of one frame, counted from 1.
[[nodiscard]] Result<void> writeFrame(const SequenceOutput& output, std::size_t number,
                                      const renderer::FrameReadback& frame) {
    auto result = app::writeDisplay(output.dir / std::format("{:06}.png", number), frame);
    if (result && output.exr) {
        result =
            platform::writeFileAtomic(output.dir / std::format("{:06}.exr", number),
                                      app::encodeExr(frame.width, frame.height, frame.radiance));
    }
    return result;
}

// Both built-in upscalers always run. Identify the actual submitted pass once; avoid
// copying all pass and resource statistics during each benchmark frame.
[[nodiscard]] bool observePasses(const renderer::Renderer& renderer, renderer::Upscaler upscaler,
                                 bool write) {
    const auto stats = renderer.stats();
    const auto hasPass = [&](std::string_view name) {
        return std::ranges::any_of(stats.passes,
                                   [name](const auto& pass) { return pass.name == name; });
    };
    const std::string_view pass = upscaler == renderer::Upscaler::Fsr3 ? "fsr3_accumulate" : "taau";
    if (!hasPass(pass) || hasPass("readback") != write) {
        return false;
    }
    logInfo("sequence observed {} pass, pixel readback: {}", pass, write ? "yes" : "no");
    return true;
}

/// Runs `world`, if any, from the time of the frame before `frame` to that of `frame`, counted
/// from 0.
[[nodiscard]] Result<void> advanceTo(std::size_t frame, double fps, runtime::World* world) {
    if (world == nullptr || frame == 0) {
        return {};
    }
    const auto at = [fps](std::size_t f) {
        return static_cast<std::uint64_t>(std::llround(static_cast<double>(f) * 1e9 / fps));
    };
    constexpr std::uint64_t kLongest = 100'000'000; // World drops ticks after a longer stall.
    for (std::uint64_t left = at(frame) - at(frame - 1); left > 0;) {
        const std::uint64_t step = std::min(left, kLongest);
        world->advance(step);
        if (world->physicsError()) {
            return std::unexpected(*world->physicsError());
        }
        left -= step;
    }
    return {};
}

/// The GPU time of each frame, as it comes in some frames later.
struct Timings {
    renderer::Renderer* renderer;
    rhi::Device* device;
    renderer::Upscaler upscaler;
    bool write;
    std::uint64_t first; ///< Device frame index of the first frame.
    std::vector<std::optional<double>> times;
    std::optional<bool> observed; ///< Whether the passes were the expected ones.

    void collect() {
        const auto sample = renderer->frameSpan();
        if (!sample || sample->frame < first || sample->frame - first >= times.size()) {
            return;
        }
        times[sample->frame - first] =
            static_cast<double>(sample->ticks) * device->timestampPeriod() / 1e6;
        if (!observed) {
            observed = observePasses(*renderer, upscaler, write);
        }
    }

    /// Waits for the frames in flight. Leaves the last beginFrame() unsubmitted; callers exit then.
    [[nodiscard]] Result<void> finish() {
        for (std::size_t i = 0; i < rhi::kFramesInFlight; ++i) {
            if (auto begun = device->beginFrame(); !begun) {
                return std::unexpected(begun.error());
            }
            renderer->collectFrameTimings();
            collect();
        }
        if (auto idle = device->waitIdle(); !idle) {
            return idle;
        }
        if (observed == false) {
            return makeError(ErrorCode::Internal, "sequence rendered unexpected passes");
        }
        if (!observed) {
            logInfo("sequence GPU passes unobserved (no timing samples)");
        }
        return {};
    }
};

Result<void> reportTimings(std::span<const std::optional<double>> times, double fps,
                           const std::filesystem::path& dir,
                           std::chrono::steady_clock::time_point start) {
    const bool write = !dir.empty();
    std::vector<double> valid;
    std::ostringstream csv;
    csv.imbue(std::locale::classic());
    if (write) {
        csv << "frame,time_s,gpu_span_ms\n";
    }
    for (std::size_t i = 0; i < times.size(); ++i) {
        if (write) {
            csv << i + 1 << ',' << static_cast<double>(i) / fps << ',';
        }
        if (const auto sample = times[i]) {
            valid.push_back(*sample);
            if (write) {
                csv << *sample;
            }
        }
        if (write) {
            csv << '\n';
        }
    }
    if (write) {
        const std::string data = csv.str();
        const auto result = platform::writeFileAtomic(
            dir / "timings.csv", std::as_bytes(std::span(data.data(), data.size())));
        if (!result) {
            return result;
        }
        const auto seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
        const double rate =
            seconds.count() > 0.0 ? static_cast<double>(times.size()) / seconds.count() : 0.0;
        logInfo("sequence export: {} frames in {:.3f} s ({:.2f} frames/s)", times.size(),
                seconds.count(), rate);
    }
    logInfo("sequence timings: {} of {} frames missing", times.size() - valid.size(), times.size());
    if (!valid.empty()) {
        logInfo("sequence GPU span p50 {:.3f} ms, p95 {:.3f} ms", app::percentile(valid, 0.50),
                app::percentile(valid, 0.95));
    }
    return {};
}

} // namespace

Result<runtime::CameraTrack> loadTrack(const std::string& track,
                                       const std::filesystem::path& assets) {
    if (!track.ends_with(".json")) {
        const auto library = runtime::AssetLibrary::open(assets);
        if (!library) {
            return std::unexpected(library.error());
        }
        const auto* entry = library->manifest().findByName(track);
        if (entry == nullptr) {
            return makeError(ErrorCode::NotFound,
                             std::format("no \"{}\" track in {}", track, assets.string()));
        }
        return library->loadCameraTrack(entry->guid);
    }
    const auto input = platform::readFile(track);
    if (!input) {
        return std::unexpected(input.error());
    }
    return runtime::parseCameraTrack(
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): view the bytes as UTF-8.
        {reinterpret_cast<const char*>(input->data()), input->size()});
}

Result<void> prepareSequenceOutput(const std::filesystem::path& dir) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (!error && std::filesystem::is_empty(dir, error) && !error) {
        return {};
    }
    return makeError(ErrorCode::Io, "sequence output must be a new or empty directory");
}

Result<void> playSequence(const runtime::CameraTrack& track, const SequencePost& defaults,
                          const SequenceOutput& output, agent_mcp::Session& session,
                          renderer::Renderer& renderer, rhi::Device& device,
                          renderer::Upscaler upscaler, runtime::World* animated) {
    const bool write = !output.dir.empty();
    renderer::Readback readbacks = write ? renderer::Readback::Display : renderer::Readback::None;
    if (output.exr) {
        readbacks = readbacks | renderer::Readback::Radiance;
    }
    session.setExtent(kCaptureExtent);
    session.setUpscaling(renderer::Taau{.renderScale = 1.0F, .upscaler = upscaler});
    const auto start = std::chrono::steady_clock::now();
    std::size_t count = 0;
    for (const runtime::CameraTrack::Shot& shot : track.shots) {
        count += shot.frames.size();
    }
    Timings timings{.renderer = &renderer,
                    .device = &device,
                    .upscaler = upscaler,
                    .write = write,
                    .first = device.frameIndex() + 1,
                    .times = std::vector<std::optional<double>>(count),
                    .observed = {}};
    std::size_t number = 0;
    for (const runtime::CameraTrack::Shot& shot : track.shots) {
        startShot(session, shot, defaults);
        for (std::size_t i = 0; i < shot.frames.size(); ++i) {
            if (auto moved = advanceTo(number, track.fps, animated); !moved) {
                return moved;
            }
            session.setViewCameras(runtime::cameraOf(shot.frames[i]),
                                   runtime::cameraOf(shot.frames[i == 0 ? 0 : i - 1]));
            const auto image =
                session.renderView(readbacks, {}, renderer::Accumulation::Temporal, i == 0);
            if (!image) {
                return std::unexpected(image.error());
            }
            ++number;
            if (write) {
                const auto result = writeFrame(output, number, *image);
                if (!result) {
                    return result;
                }
            }
            timings.collect();
        }
    }
    if (auto finished = timings.finish(); !finished) {
        return finished;
    }
    return reportTimings(timings.times, track.fps, output.dir, start);
}

} // namespace kagami::mirror0
