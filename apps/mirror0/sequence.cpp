// SPDX-License-Identifier: Apache-2.0
#include "sequence.hpp"

#include "capture.hpp"

#include <kagami/agent_mcp/perception.hpp>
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
#include <memory>
#include <numbers>
#include <sstream>

namespace kagami::mirror0 {
namespace {

constexpr double kPi = std::numbers::pi_v<double>;

[[nodiscard]] Result<double> number(yyjson_val* value, double low, double high,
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
[[nodiscard]] Result<std::array<double, N>> array(yyjson_val* val, double limit,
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

[[nodiscard]] Result<renderer::CameraDesc> camera(yyjson_val* v, const std::string& path) {
    if (!yyjson_is_obj(v)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: expected a camera object", path));
    }
    const auto p = array<3>(yyjson_obj_get(v, "position"), std::numeric_limits<double>::max(),
                            path + ".position");
    const auto q = array<4>(yyjson_obj_get(v, "rotation"), 1.001, path + ".rotation");
    if (!p) {
        return std::unexpected(p.error());
    }
    if (!q) {
        return std::unexpected(q.error());
    }
    const double len = std::hypot(std::hypot((*q)[0], (*q)[1]), std::hypot((*q)[2], (*q)[3]));
    if (std::abs(len - 1.0) > 1e-3) {
        return makeError(ErrorCode::InvalidArgument,
                         path + ".rotation: expected a unit quaternion");
    }
    renderer::CameraDesc c{
        .position = {(*p)[0], (*p)[1], (*p)[2]},
        .rotation = {static_cast<float>((*q)[0] / len), static_cast<float>((*q)[1] / len),
                     static_cast<float>((*q)[2] / len), static_cast<float>((*q)[3] / len)}};
    struct Field {
        const char* name;
        float renderer::CameraDesc::* member;
        double low;
        double high;
    };
    constexpr double tiny = std::numeric_limits<float>::min();
    constexpr double huge = std::numeric_limits<float>::max();
    const std::array fields{
        Field{"verticalFov", &renderer::CameraDesc::verticalFov, 1e-5, kPi - 1e-5},
        Field{"focalLength", &renderer::CameraDesc::focalLength, tiny, huge},
        Field{"focusDistance", &renderer::CameraDesc::focusDistance, tiny, huge},
        Field{"fNumber", &renderer::CameraDesc::fNumber, 0.0, huge},
        Field{"shutterAngle", &renderer::CameraDesc::shutterAngle, 0.0, 2.0 * kPi},
        Field{"ev100", &renderer::CameraDesc::ev100, -huge, huge},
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
    if (yyjson_val* blades = yyjson_obj_get(v, "bladeCount")) {
        const auto count = yyjson_get_uint(blades);
        if (!yyjson_is_uint(blades) || (count != 0 && (count < 3 || count > 16))) {
            return makeError(ErrorCode::InvalidArgument, path + ".bladeCount: expected 0 or 3..16");
        }
        c.bladeCount = static_cast<std::uint32_t>(count);
    }
    if (yyjson_val* tilt = yyjson_obj_get(v, "tiltShift")) {
        const auto a = array<2>(tilt, (kPi / 2.0) - 1e-5, path + ".tiltShift");
        if (!a) {
            return std::unexpected(a.error());
        }
        c.tiltShift = {static_cast<float>((*a)[0]), static_cast<float>((*a)[1])};
    }
    return c;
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

} // namespace

Result<Sequence> parseSequence(std::string_view json) {
    yyjson_read_err error{};
    const std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
        yyjson_read_opts(const_cast<char*>(json.data()), json.size(), 0, nullptr, &error),
        yyjson_doc_free);
    if (!doc) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("sequence JSON at byte {}: {}", error.pos, error.msg));
    }
    auto* root = yyjson_doc_get_root(doc.get());
    auto* version = yyjson_obj_get(root, "version");
    if (!yyjson_is_uint(version) || yyjson_get_uint(version) != 1) {
        return makeError(ErrorCode::InvalidArgument, "sequence.version: expected 1");
    }
    Sequence sequence;
    if (auto* fps = yyjson_obj_get(root, "fps")) {
        const auto n = number(fps, 1.0, 1000.0, "sequence.fps");
        if (!n) {
            return std::unexpected(n.error());
        }
        sequence.fps = *n;
    }
    auto* shots = yyjson_obj_get(root, "shots");
    if (!yyjson_is_arr(shots) || yyjson_arr_size(shots) == 0) {
        return makeError(ErrorCode::InvalidArgument, "sequence.shots: expected a nonempty array");
    }
    for (std::size_t shot = 0; shot < yyjson_arr_size(shots); ++shot) {
        auto* frames = yyjson_obj_get(yyjson_arr_get(shots, shot), "frames");
        const auto path = std::format("shots[{}].frames", shot);
        if (!yyjson_is_arr(frames) || yyjson_arr_size(frames) == 0) {
            return makeError(ErrorCode::InvalidArgument, path + ": expected a nonempty array");
        }
        for (std::size_t i = 0; i < yyjson_arr_size(frames); ++i) {
            const auto view = camera(yyjson_arr_get(frames, i), std::format("{}[{}]", path, i));
            if (!view) {
                return std::unexpected(view.error());
            }
            sequence.frames.push_back({.camera = *view, .cut = i == 0});
        }
    }
    return sequence;
}

Result<Sequence> loadSequence(const std::filesystem::path& path) {
    const auto input = platform::readFile(path);
    if (!input) {
        return std::unexpected(input.error());
    }
    return parseSequence({reinterpret_cast<const char*>(input->data()), input->size()});
}

Result<void> prepareSequenceOutput(const std::filesystem::path& dir) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (!error && std::filesystem::is_empty(dir, error) && !error) {
        return {};
    }
    return makeError(ErrorCode::Io, "sequence output must be a new or empty directory");
}

Result<void> playSequence(const Sequence& sequence, const std::filesystem::path& dir,
                          agent_mcp::Session& session, renderer::Renderer& renderer,
                          rhi::Device& device) {
    const bool write = !dir.empty();
    session.setExtent(kCaptureExtent);
    session.setUpscaling(renderer::Taau{.renderScale = 1.0F});
    const auto start = std::chrono::steady_clock::now();
    const auto first = device.frameIndex() + 1;
    std::vector<std::optional<double>> times(sequence.frames.size());
    const auto collect = [&]() {
        const auto sample = renderer.frameSpan();
        if (sample && sample->frame >= first && sample->frame - first < times.size()) {
            times[sample->frame - first] =
                static_cast<double>(sample->ticks) * device.timestampPeriod() / 1e6;
        }
    };
    for (std::size_t i = 0; i < sequence.frames.size(); ++i) {
        const auto& f = sequence.frames[i];
        const auto& prev = sequence.frames[f.cut ? i : i - 1];
        session.setViewCameras(f.camera, prev.camera);
        const auto image =
            session.renderView(write ? renderer::Readback::Display : renderer::Readback::None, {},
                               renderer::Accumulation::Temporal, f.cut);
        if (!image) {
            return std::unexpected(image.error());
        }
        if (write) {
            const auto result = writeDisplay(dir / std::format("{:06}.png", i + 1), *image);
            if (!result) {
                return result;
            }
        }
        collect();
    }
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
    std::vector<double> valid;
    std::ostringstream csv;
    csv.imbue(std::locale::classic());
    if (write) {
        csv << "frame,time_s,gpu_span_ms\n";
    }
    for (std::size_t i = 0; i < times.size(); ++i) {
        if (write) {
            csv << i + 1 << ',' << static_cast<double>(i) / sequence.fps << ',';
        }
        if (times[i]) {
            valid.push_back(*times[i]);
            if (write) {
                csv << *times[i];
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
        logInfo("sequence export: {} frames in {:.3f} s ({:.2f} frames/s)", times.size(),
                seconds.count(), static_cast<double>(times.size()) / seconds.count());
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

} // namespace kagami::mirror0
