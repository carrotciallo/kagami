// SPDX-License-Identifier: Apache-2.0
#include "sequence.hpp"

#include "arguments.hpp"
#include "capture.hpp"
#include "exr.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/json.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <yyjson.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <locale>
#include <numbers>
#include <sstream>
#include <utility>

namespace kagami::mirror0 {
namespace {

constexpr double kPi = std::numbers::pi_v<double>;

[[nodiscard]] Result<double> number(const yyjson_val* value, double low, double high,
                                    std::string_view path) {
    if (!yyjson_is_num(value)) {
        return makeError(ErrorCode::InvalidArgument, std::format("{}: expected a number", path));
    }
    const double n = yyjson_get_num(value);
    if (!std::isfinite(n) || n < low || n > high) {
        return makeError(ErrorCode::InvalidArgument, std::format("{}: out of range", path));
    }
    return n;
}

template <std::size_t N>
[[nodiscard]] Result<std::array<double, N>> array(const yyjson_val* val, double limit,
                                                  std::string_view path) {
    if (!yyjson_is_arr(val) || yyjson_arr_size(val) != N) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: expected {} numbers", path, N));
    }
    std::array<double, N> a{};
    for (std::size_t i = 0; i < N; ++i) {
        const auto v =
            number(yyjson_arr_get(val, i), -limit, limit, std::format("{}[{}]", path, i));
        if (!v) {
            return std::unexpected(v.error());
        }
        a[i] = *v;
    }
    return a;
}

[[nodiscard]] Result<Quat> rotation(const yyjson_val* val, const std::string& path) {
    const auto q = array<4>(val, 1.001, path);
    if (!q) {
        return std::unexpected(q.error());
    }
    const double len = std::hypot(std::hypot((*q)[0], (*q)[1]), std::hypot((*q)[2], (*q)[3]));
    if (std::abs(len - 1.0) > 1e-3) {
        return makeError(ErrorCode::InvalidArgument, path + ": expected a unit quaternion");
    }
    return Quat{static_cast<float>((*q)[0] / len), static_cast<float>((*q)[1] / len),
                static_cast<float>((*q)[2] / len), static_cast<float>((*q)[3] / len)};
}

[[nodiscard]] Result<renderer::CameraDesc> camera(const yyjson_val* v, const std::string& path) {
    if (!yyjson_is_obj(v)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: expected a camera object", path));
    }
    const auto p = array<3>(yyjson_obj_get(v, "position"), std::numeric_limits<double>::max(),
                            path + ".position");
    const auto q = rotation(yyjson_obj_get(v, "rotation"), path + ".rotation");
    if (!p) {
        return std::unexpected(p.error());
    }
    if (!q) {
        return std::unexpected(q.error());
    }
    renderer::CameraDesc c{.position = {(*p)[0], (*p)[1], (*p)[2]}, .rotation = *q};
    struct Field {
        const char* name;
        float renderer::CameraDesc::* member;
        double low;
        double high;
    };
    constexpr double kMinPositive = std::numeric_limits<float>::min();
    constexpr double kMaxFloat = std::numeric_limits<float>::max();
    const std::array fields{
        Field{"verticalFov", &renderer::CameraDesc::verticalFov, 1e-5, kPi - 1e-5},
        Field{"focalLength", &renderer::CameraDesc::focalLength, kMinPositive, kMaxFloat},
        Field{"focusDistance", &renderer::CameraDesc::focusDistance, kMinPositive, kMaxFloat},
        Field{"fNumber", &renderer::CameraDesc::fNumber, 0.0, kMaxFloat},
        Field{"shutterAngle", &renderer::CameraDesc::shutterAngle, 0.0, 2.0 * kPi},
        Field{"ev100", &renderer::CameraDesc::ev100, -kMaxFloat, kMaxFloat},
    };
    for (const Field& f : fields) {
        const auto n = number(yyjson_obj_get(v, f.name), f.low, f.high, path + "." + f.name);
        if (!n) {
            return std::unexpected(n.error());
        }
        c.*f.member = static_cast<float>(*n);
    }
    if (c.fNumber > 0.0F && c.fNumber < 0.5F) {
        return makeError(ErrorCode::InvalidArgument,
                         path + ".fNumber: expected zero or at least 0.5");
    }
    if (c.fNumber > 0.0F && c.focusDistance < c.focalLength * renderer::kMinFocusRatio) {
        return makeError(ErrorCode::InvalidArgument,
                         path + ".focusDistance: expected at least 1.01 focalLength");
    }
    if (const yyjson_val* blades = yyjson_obj_get(v, "bladeCount")) {
        const auto count = yyjson_get_uint(blades);
        if (!yyjson_is_uint(blades) || (count != 0 && (count < 3 || count > 16))) {
            return makeError(ErrorCode::InvalidArgument, path + ".bladeCount: expected 0 or 3..16");
        }
        c.bladeCount = static_cast<std::uint32_t>(count);
    }
    if (const yyjson_val* tilt = yyjson_obj_get(v, "tiltShift")) {
        const auto a = array<2>(tilt, (kPi / 2.0) - 1e-5, path + ".tiltShift");
        if (!a) {
            return std::unexpected(a.error());
        }
        c.tiltShift = {static_cast<float>((*a)[0]), static_cast<float>((*a)[1])};
    }
    return c;
}

[[nodiscard]] Result<agent_mcp::Session::ViewSun> sun(const yyjson_val* v,
                                                      const std::string& path) {
    const auto q = rotation(yyjson_obj_get(v, "rotation"), path + ".rotation");
    if (!q) {
        return std::unexpected(q.error());
    }
    constexpr double kMaxFloat = std::numeric_limits<float>::max();
    const auto intensity =
        number(yyjson_obj_get(v, "intensity"), 0.0, kMaxFloat, path + ".intensity");
    if (!intensity) {
        return std::unexpected(intensity.error());
    }
    const auto color = array<3>(yyjson_obj_get(v, "color"), kMaxFloat, path + ".color");
    if (!color) {
        return std::unexpected(color.error());
    }
    if (std::ranges::min(*color) < 0.0) {
        return makeError(ErrorCode::InvalidArgument, path + ".color: out of range");
    }
    const auto radius = number(yyjson_obj_get(v, "angularRadius"), 0.0, (kPi / 2.0) - 1e-5,
                               path + ".angularRadius");
    if (!radius) {
        return std::unexpected(radius.error());
    }
    return agent_mcp::Session::ViewSun{.rotation = *q,
                                       .intensity = static_cast<float>(*intensity),
                                       .color = {static_cast<float>((*color)[0]),
                                                 static_cast<float>((*color)[1]),
                                                 static_cast<float>((*color)[2])},
                                       .angularRadius = static_cast<float>(*radius)};
}

[[nodiscard]] Result<SequencePost> post(const yyjson_val* v, SequencePost p,
                                        const std::string& path) {
    if (!yyjson_is_obj(v)) {
        return makeError(ErrorCode::InvalidArgument, path + ": expected an object");
    }
    // Every field is optional, so only this check catches a misspelled one.
    if (const auto key = json::unknownKey(v, {"bloom", "flare", "glare", "vignette", "look"})) {
        return makeError(ErrorCode::InvalidArgument, std::format("{}.{}: unknown", path, *key));
    }
    constexpr std::array kFields{
        std::pair{"bloom", &SequencePost::bloom},
        std::pair{"flare", &SequencePost::flare},
        std::pair{"glare", &SequencePost::glare},
        std::pair{"vignette", &SequencePost::vignette},
    };
    for (const auto& [name, member] : kFields) {
        if (const auto* value = yyjson_obj_get(v, name)) {
            const auto n = number(value, 0.0, 1.0, path + "." + name);
            if (!n) {
                return std::unexpected(n.error());
            }
            p.*member = static_cast<float>(*n);
        }
    }
    if (const auto* value = yyjson_obj_get(v, "look")) {
        const auto look =
            app::parseLook(yyjson_is_str(value) ? yyjson_get_str(value) : std::string_view{});
        if (!look) {
            return makeError(ErrorCode::InvalidArgument, path + ".look: expected aces or agx");
        }
        p.look = *look;
    }
    return p;
}

[[nodiscard]] Result<SequenceShot> shotSettings(const yyjson_val* v, const SequencePost& defaults,
                                                const std::string& path) {
    SequenceShot shot{.post = defaults};
    if (const auto* value = yyjson_obj_get(v, "post")) {
        const auto parsed = post(value, defaults, path + ".post");
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        shot.post = *parsed;
    }
    if (const auto* value = yyjson_obj_get(v, "sun")) {
        const auto parsed = sun(value, path + ".sun");
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        shot.sun = *parsed;
    }
    return shot;
}

[[nodiscard]] Result<void> writeDisplay(const std::filesystem::path& path,
                                        const renderer::FrameReadback& frame) {
    std::vector<std::uint8_t> rgba(frame.display.size() * sizeof(std::uint32_t));
    std::memcpy(rgba.data(), frame.display.data(), rgba.size());
    auto png = agent_mcp::encodePng(frame.width, frame.height, rgba);
    if (!png) {
        return std::unexpected(png.error());
    }
    return platform::writeFileAtomic(path, *png);
}

// The images of one frame, counted from 1.
[[nodiscard]] Result<void> writeFrame(const SequenceOutput& output, std::size_t number,
                                      const renderer::FrameReadback& frame) {
    auto result = writeDisplay(output.dir / std::format("{:06}.png", number), frame);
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
    std::ranges::sort(valid);
    logInfo("sequence timings: {} of {} frames missing", times.size() - valid.size(), times.size());
    if (!valid.empty()) {
        const auto percentile = [&](double q) {
            return valid[static_cast<std::size_t>(
                             std::ceil(q * static_cast<double>(valid.size()))) -
                         1];
        };
        logInfo("sequence GPU span p50 {:.3f} ms, p95 {:.3f} ms", percentile(0.50),
                percentile(0.95));
    }
    return {};
}

} // namespace

Result<Sequence> parseSequence(std::string_view json, const SequencePost& defaults) {
    const auto doc = kagami::json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const auto* root = yyjson_doc_get_root(doc->get());
    const auto* version = yyjson_obj_get(root, "version");
    if (!yyjson_is_uint(version) || yyjson_get_uint(version) != 1) {
        return makeError(ErrorCode::InvalidArgument, "sequence.version: expected 1");
    }
    Sequence sequence;
    if (const auto* fps = yyjson_obj_get(root, "fps")) {
        const auto n = number(fps, 1.0, 1000.0, "sequence.fps");
        if (!n) {
            return std::unexpected(n.error());
        }
        sequence.fps = *n;
    }
    const auto* shots = yyjson_obj_get(root, "shots");
    if (!yyjson_is_arr(shots) || yyjson_arr_size(shots) == 0) {
        return makeError(ErrorCode::InvalidArgument, "sequence.shots: expected a nonempty array");
    }
    for (std::size_t shot = 0; shot < yyjson_arr_size(shots); ++shot) {
        const auto* entry = yyjson_arr_get(shots, shot);
        const auto settings = shotSettings(entry, defaults, std::format("shots[{}]", shot));
        if (!settings) {
            return std::unexpected(settings.error());
        }
        sequence.shots.push_back(*settings);
        const auto* frames = yyjson_obj_get(entry, "frames");
        const auto path = std::format("shots[{}].frames", shot);
        if (!yyjson_is_arr(frames) || yyjson_arr_size(frames) == 0) {
            return makeError(ErrorCode::InvalidArgument, path + ": expected a nonempty array");
        }
        for (std::size_t i = 0; i < yyjson_arr_size(frames); ++i) {
            const auto view = camera(yyjson_arr_get(frames, i), std::format("{}[{}]", path, i));
            if (!view) {
                return std::unexpected(view.error());
            }
            sequence.frames.push_back({.camera = *view, .shot = shot, .cut = i == 0});
        }
    }
    return sequence;
}

Result<Sequence> loadSequence(const std::filesystem::path& path, const SequencePost& defaults) {
    const auto input = platform::readFile(path);
    if (!input) {
        return std::unexpected(input.error());
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): view the file bytes as UTF-8.
    return parseSequence({reinterpret_cast<const char*>(input->data()), input->size()}, defaults);
}

Result<void> prepareSequenceOutput(const std::filesystem::path& dir) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (!error && std::filesystem::is_empty(dir, error) && !error) {
        return {};
    }
    return makeError(ErrorCode::Io, "sequence output must be a new or empty directory");
}

Result<void> playSequence(const Sequence& sequence, const SequenceOutput& output,
                          agent_mcp::Session& session, renderer::Renderer& renderer,
                          rhi::Device& device, renderer::Upscaler upscaler) {
    const bool write = !output.dir.empty();
    renderer::Readback readbacks = write ? renderer::Readback::Display : renderer::Readback::None;
    if (output.exr) {
        readbacks = readbacks | renderer::Readback::Radiance;
    }
    session.setExtent(kCaptureExtent);
    session.setUpscaling(renderer::Taau{.renderScale = 1.0F, .upscaler = upscaler});
    const auto start = std::chrono::steady_clock::now();
    const auto first = device.frameIndex() + 1;
    std::vector<std::optional<double>> times(sequence.frames.size());
    std::optional<bool> observed;
    const auto collect = [&] {
        const auto sample = renderer.frameSpan();
        if (!sample || sample->frame < first || sample->frame - first >= times.size()) {
            return;
        }
        times[sample->frame - first] =
            static_cast<double>(sample->ticks) * device.timestampPeriod() / 1e6;
        if (!observed) {
            observed = observePasses(renderer, upscaler, write);
        }
    };
    for (std::size_t i = 0; i < sequence.frames.size(); ++i) {
        const auto& f = sequence.frames[i];
        const auto& prev = sequence.frames[f.cut ? i : i - 1];
        if (f.cut) {
            const auto& [post, sun] = sequence.shots[f.shot];
            session.setPost(post.bloom, post.flare, post.glare, post.vignette);
            session.setLook(post.look);
            session.setViewSun(sun);
        }
        session.setViewCameras(f.camera, prev.camera);
        const auto image =
            session.renderView(readbacks, {}, renderer::Accumulation::Temporal, f.cut);
        if (!image) {
            return std::unexpected(image.error());
        }
        if (write) {
            const auto result = writeFrame(output, i + 1, *image);
            if (!result) {
                return result;
            }
        }
        collect();
    }
    // Leaves the last beginFrame() unsubmitted; callers exit after waitIdle().
    for (std::size_t i = 0; i < rhi::kFramesInFlight; ++i) {
        if (auto begun = device.beginFrame(); !begun) {
            return std::unexpected(begun.error());
        }
        renderer.collectFrameTimings();
        collect();
    }
    if (auto idle = device.waitIdle(); !idle) {
        return idle;
    }
    if (observed == false) {
        return makeError(ErrorCode::Internal, "sequence rendered unexpected passes");
    }
    if (!observed) {
        logInfo("sequence GPU passes unobserved (no timing samples)");
    }
    return reportTimings(times, sequence.fps, output.dir, start);
}

} // namespace kagami::mirror0
