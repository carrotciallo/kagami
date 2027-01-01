// SPDX-License-Identifier: Apache-2.0
#include "run.hpp"

#include "stage.hpp"

#include <kagami/core/color.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/settings.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <utility>

namespace kagami::bench {
namespace {

/// Frames after a readback that do not count: it leaves the GPU idle, and its clocks fall.
constexpr std::uint32_t kRecoveryFrames = 30;
constexpr std::uint32_t kCrop = 420; ///< Pixels of a region in a strip, at most.

/// Without a window. References are of half the size (metrics.hpp).
[[nodiscard]] Result<void> render(Play& play, renderer::Accumulation accumulation, bool reset,
                                  renderer::Readback readbacks) {
    const Options& options = play.machine->options;
    const std::uint32_t part = accumulation == renderer::Accumulation::Converge ? 2 : 1;
    return play.machine->device->beginFrame().and_then([&] {
        return play.render(accumulation, reset,
                           {.extent = {options.width / part, options.height / part},
                            .encoding = rhi::DisplayEncoding::Hdr10,
                            .readbacks = readbacks},
                           play.tick - 1);
    });
}

[[nodiscard]] Result<Reference> trace(Machine& machine, const Test& test) {
    auto played = play(machine, test);
    if (!played) {
        return std::unexpected(played.error());
    }
    using renderer::Accumulation;
    using renderer::Readback;
    const std::uint32_t samples = machine.options.samples;
    const std::int64_t last = std::int64_t{test.imagesFrom} + test.images - 1;
    // Samples `from` to `to`, on top of those before.
    const auto converge = [&](std::uint32_t from, std::uint32_t to,
                              Readback readbacks) -> Result<void> {
        for (std::uint32_t i = from; i < to; ++i) {
            const bool end = i + 1 == to;
            if (auto done = render(*played, Accumulation::Converge, i == 0,
                                   end ? readbacks : Readback::None);
                !done) {
                return done;
            }
        }
        return {};
    };
    if (auto done = played->skipTo(last - kUncoveredTicks); !done) {
        return std::unexpected(done.error());
    }
    for (std::uint32_t i = 0; i < kWarmFrames; ++i) { // Textures and geometry arrive.
        if (auto done = render(*played, Accumulation::Temporal, i == 0, Readback::None); !done) {
            return std::unexpected(done.error());
        }
    }
    auto done = converge(0, 1, Readback::Depth);
    if (!done) {
        return std::unexpected(done.error());
    }
    auto earlier = machine.renderer->readback();
    if (!earlier) {
        return std::unexpected(earlier.error());
    }
    done =
        played->skipTo(last).and_then([&] { return converge(0, samples / 2, Readback::Radiance); });
    if (!done) {
        return std::unexpected(done.error());
    }
    auto half = machine.renderer->readback();
    if (!half) {
        return std::unexpected(half.error());
    }
    done = converge(samples / 2, samples, Readback::Radiance | Readback::Depth);
    if (!done) {
        return std::unexpected(done.error());
    }
    auto image = machine.renderer->readback();
    if (!image) {
        return std::unexpected(image.error());
    }
    return Reference{.width = image->width,
                     .height = image->height,
                     .radiance = std::move(image->radiance),
                     .radianceHalf = std::move(half->radiance),
                     .depth = std::move(image->depth),
                     .depthEarlier = std::move(earlier->depth)};
}

[[nodiscard]] Result<std::optional<Reference>> referenceOf(Machine& machine, const Test& test) {
    const Options& options = machine.options;
    if (options.samples == 0) {
        return std::nullopt;
    }
    const auto path =
        options.references / std::format("{}_{}x{}.ref", test.name, options.width, options.height);
    if (auto kept = loadReference(path, test, options.samples)) {
        return kept;
    }
    logInfo("{}: tracing a reference of {} samples", test.name, options.samples);
    auto traced = trace(machine, test);
    if (!traced) {
        return std::unexpected(traced.error());
    }
    if (auto saved = saveReference(path, test, options.samples, *traced); !saved) {
        return std::unexpected(saved.error());
    }
    return std::move(*traced);
}

/// Part of a frame, for the report.
struct Window {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

/// `shrink` is how much smaller than the frames the image `rgba` is.
void draw(Picture& into, std::uint32_t left, std::span<const float> rgba, std::uint32_t stride,
          const Window& from, float ev100, std::uint32_t shrink = 1) {
    constexpr Mat3d kToDisplay = inverse(color::kRec709ToRec2020);
    for (std::uint32_t y = 0; y < from.height; ++y) {
        for (std::uint32_t x = 0; x < from.width; ++x) {
            const auto p = pixelAt(rgba, (std::size_t{(from.y + y) / shrink} * stride) +
                                             ((from.x + x) / shrink));
            const float luminance = luminanceOf(p);
            const double gain = luminance > 0.0F ? shown(luminance, ev100 + 1.0F) / luminance : 0.0;
            const Vec3d c = kToDisplay * Vec3d{p[0] * gain, p[1] * gain, p[2] * gain};
            const auto out = std::span(into.pixels)
                                 .subspan(((std::size_t{y} * into.width) + left + x) * 4)
                                 .first<4>();
            const auto encode = [](double v) {
                return static_cast<std::uint8_t>(
                    std::lround(255.0 * std::pow(std::clamp(v, 0.0, 1.0), 1.0 / 2.2)));
            };
            out[0] = encode(c.x);
            out[1] = encode(c.y);
            out[2] = encode(c.z);
            out[3] = 255;
        }
    }
}

[[nodiscard]] Picture blank(std::uint32_t width, std::uint32_t height) {
    return {.width = width,
            .height = height,
            .pixels = std::vector<std::uint8_t>(std::size_t{width} * height * 4, 255)};
}

/// The middle of a region, of whole blocks.
[[nodiscard]] Window cropOf(const Region& region, std::uint32_t width, std::uint32_t height) {
    const auto side = [](float from, float to, std::uint32_t size, std::uint32_t& at) {
        const float length = std::min((to - from) * static_cast<float>(size), float{kCrop});
        at = static_cast<std::uint32_t>((((from + to) * static_cast<float>(size)) - length) / 2);
        return std::max(static_cast<std::uint32_t>(length), 1U);
    };
    Window out;
    out.width = side(region.rect[0], region.rect[2], width, out.x);
    out.height = side(region.rect[1], region.rect[3], height, out.y);
    return out;
}

/// What the strips show: the reference first, then the first, middle and last frame.
void drawStrips(std::vector<RegionResult>& regions, std::uint32_t column,
                std::span<const float> rgba, std::uint32_t width, std::uint32_t height, float ev100,
                std::uint32_t shrink = 1) {
    for (RegionResult& region : regions) {
        const Window window = cropOf(region.region, width, height);
        draw(region.strip, column * (window.width + 4), rgba, width / shrink, window, ev100,
             shrink);
    }
}

/// Times come in some frames after the frame they are of.
struct Timer {
    const Machine* machine;
    TestResult* result;
    std::set<std::uint64_t> counted; ///< Device frames.
    std::uint64_t seen = 0;
    std::uint64_t before = 0; ///< When the last frame that counts began, or 0.

    void begin(bool counts) {
        const std::uint64_t now = platform::monotonicNanoseconds();
        if (before != 0) {
            result->frameMs.push_back(static_cast<double>(now - before) * 1e-6);
        }
        before = counts ? now : 0;
    }
    void end(bool counts) {
        if (counts) {
            counted.insert(machine->device->frameIndex());
        }
        const auto span = machine->renderer->frameSpan();
        if (!span || span->frame == seen || !counted.contains(span->frame)) {
            return;
        }
        seen = span->frame;
        const double ms = machine->device->timestampPeriod() * 1e-6;
        result->gpuMs.push_back(static_cast<double>(span->ticks) * ms);
        const renderer::GpuStats stats = machine->renderer->stats();
        std::map<std::string, double> passes; // A pass may run more than once.
        for (const rg::PassTiming& pass : stats.passes) {
            passes[std::string(pass.name)] += static_cast<double>(pass.end - pass.begin) * ms;
        }
        for (const auto& [name, time] : passes) {
            result->passMs[name].push_back(time);
        }
        const float scale = static_cast<float>(stats.internalExtent.width) /
                            static_cast<float>(machine->options.width);
        result->leastScale = std::min(result->leastScale, scale);
        result->mostScale = std::max(result->mostScale, scale);
        result->memory = std::max(result->memory, stats.memory.deviceLocalUsage);
        result->triangles = std::max(result->triangles, stats.triangles);
        result->meshlets = std::max(result->meshlets, stats.drawnMeshlets);
    }
};

/// The frames that are read back, for the metrics and for the report.
struct Judge {
    const Test* test = nullptr;
    const Reference* truth = nullptr; ///< Or null.
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    Recorder recorder;
    TestResult* result = nullptr;

    [[nodiscard]] std::uint32_t firstColumn() const { return truth == nullptr ? 0 : 1; }

    void begin() const {
        for (const Region& region : test->regions) {
            const Window window = cropOf(region, width, height);
            const std::uint32_t columns = firstColumn() + 3;
            result->regions.push_back(
                {.region = region,
                 .values = {},
                 .strip = blank((columns * (window.width + 4)) - 4, window.height)});
        }
        if (truth != nullptr) {
            drawStrips(result->regions, 0, truth->radiance, width, height, test->ev100, 2);
            result->reference = blank(truth->width, truth->height);
            draw(result->reference, 0, truth->radiance, truth->width,
                 {0, 0, truth->width, truth->height}, test->ev100);
        }
    }
    void add(std::uint32_t index, std::span<const float> radiance) {
        recorder.add(radiance);
        const std::array kept{0U, test->images / 2, test->images - 1};
        for (std::uint32_t k = 0; k < kept.size(); ++k) {
            if (kept.at(k) == index) {
                drawStrips(result->regions, firstColumn() + k, radiance, width, height,
                           test->ev100);
            }
        }
        if (index + 1 == test->images) {
            result->image = blank(width, height);
            draw(result->image, 0, radiance, width, {0, 0, width, height}, test->ev100);
        }
    }
    void end() const {
        for (RegionResult& region : result->regions) {
            region.values = recorder.measure(region.region, truth);
        }
        result->change = blank(width / kBlock, height / kBlock);
        const std::vector<float> change = recorder.blockChange();
        for (std::size_t i = 0; i < change.size(); ++i) {
            const float level = std::min(change[i] / 0.05F, 1.0F);
            std::ranges::fill(std::span(result->change.pixels).subspan(i * 4, 3),
                              static_cast<std::uint8_t>(level * 255.0F));
        }
    }
};

[[nodiscard]] Result<TestResult> measure(Machine& machine, const Test& test) {
    const auto reference = referenceOf(machine, test);
    if (!reference) {
        return std::unexpected(reference.error());
    }
    auto played = play(machine, test);
    if (!played) {
        return std::unexpected(played.error());
    }
    const Options& options = machine.options;
    TestResult result{.name = test.name, .title = test.title, .shows = test.shows};
    Judge judge{.test = &test,
                .truth = *reference ? &**reference : nullptr,
                .width = options.width,
                .height = options.height,
                .recorder = {*machine.jobs, options.width, options.height, test.ev100},
                .result = &result};
    Timer timer{.machine = &machine, .result = &result, .counted = {}};
    judge.begin();
    auto done = played->skipTo(-std::int64_t{kWarmFrames});
    for (bool reset = true; done && played->tick < std::int64_t{test.ticks}; reset = false) {
        const std::int64_t at = played->tick - test.imagesFrom;
        const bool image = at >= 0 && at < std::int64_t{test.images};
        const bool counts =
            played->tick >= 0 && (at < 0 || at >= std::int64_t{test.images} + kRecoveryFrames);
        timer.begin(counts);
        done = render(*played, renderer::Accumulation::Temporal, reset,
                      image ? renderer::Readback::Radiance : renderer::Readback::None);
        timer.end(counts);
        if (done && image) {
            done = machine.renderer->readback().transform([&](const renderer::FrameReadback& f) {
                judge.add(static_cast<std::uint32_t>(at), f.radiance);
            });
        }
        done = done.and_then([&] { return played->step(); });
    }
    if (!done) {
        return std::unexpected(done.error());
    }
    judge.end();
    return result;
}

} // namespace

Result<Results> run(const Options& options, const Plan& plan) {
    auto machine = openMachine(options);
    if (!machine) {
        return std::unexpected(machine.error());
    }
    const rhi::AdapterInfo& adapter = (*machine)->device->adapter();
    Results results{.adapter = adapter.name, .driver = adapter.driverInfo, .tests = {}};
    for (const Test& test : plan.tests) {
        if (!options.only.empty() && !std::ranges::contains(options.only, test.name)) {
            continue;
        }
        logInfo("{}: {}", test.name, test.title);
        auto result = measure(**machine, test);
        if (!result) {
            return std::unexpected(result.error());
        }
        results.tests.push_back(std::move(*result));
    }
    if (auto idle = (*machine)->device->waitIdle(); !idle) {
        return std::unexpected(idle.error());
    }
    return results;
}

} // namespace kagami::bench
