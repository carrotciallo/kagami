// SPDX-License-Identifier: Apache-2.0
#include "validation.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/camera_track.hpp>

#include <yyjson.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kMagic = 0x4B52544B; // "KTRK"
constexpr std::uint32_t kVersion = 1;
constexpr double kMaxFps = 1000.0;
constexpr std::array kIntensities{
    std::pair{"bloom", &CameraTrack::Post::bloom},
    std::pair{"flare", &CameraTrack::Post::flare},
    std::pair{"glare", &CameraTrack::Post::glare},
    std::pair{"vignette", &CameraTrack::Post::vignette},
};

[[nodiscard]] std::unexpected<Error> invalid(std::string message) {
    return makeError(ErrorCode::InvalidArgument, std::move(message));
}

/// False for NaN.
[[nodiscard]] bool within(double v, double low, double high) noexcept {
    return v >= low && v <= high;
}

/// Reads the members of a JSON object and keeps the first error, which names the member.
struct Object {
    const yyjson_val* json = nullptr;
    std::string path;
    std::optional<std::string> error;

    void fail(std::string_view name, std::string_view expected) {
        if (!error) {
            error = std::format("{}.{}: expected {}", path, name, expected);
        }
    }
    [[nodiscard]] double number(const char* name, double low, double high) {
        const yyjson_val* value = yyjson_obj_get(json, name);
        const double n = yyjson_get_num(value);
        if (!yyjson_is_num(value) || !within(n, low, high)) {
            fail(name, std::format("a number from {} to {}", low, high));
            return low;
        }
        return n;
    }
    /// Any that a float holds; the ranges are up to the component's validation.
    [[nodiscard]] float real(const char* name) {
        constexpr double kMax = std::numeric_limits<float>::max();
        return static_cast<float>(number(name, -kMax, kMax));
    }
    template <std::size_t N>
    [[nodiscard]] std::array<double, N> numbers(const char* name) {
        const yyjson_val* value = yyjson_obj_get(json, name);
        std::array<double, N> out{};
        bool valid = yyjson_is_arr(value) && yyjson_arr_size(value) == N;
        for (std::size_t i = 0; i < N && valid; ++i) {
            const yyjson_val* item = yyjson_arr_get(value, i);
            out[i] = yyjson_get_num(item);
            valid = yyjson_is_num(item) && std::isfinite(out[i]);
        }
        if (!valid) {
            fail(name, std::format("{} numbers", N));
        }
        return out;
    }
    [[nodiscard]] Quat rotation() {
        const auto q = numbers<4>("rotation");
        const double length = std::hypot(std::hypot(q[0], q[1]), std::hypot(q[2], q[3]));
        if (!(std::abs(length - 1.0) <= 1e-3)) {
            fail("rotation", "a unit quaternion");
            return {};
        }
        return {static_cast<float>(q[0] / length), static_cast<float>(q[1] / length),
                static_cast<float>(q[2] / length), static_cast<float>(q[3] / length)};
    }
};

/// The values a file of either format can hold.
[[nodiscard]] Result<void> validate(const CameraTrack& track) {
    if (!within(track.fps, 1.0, kMaxFps)) {
        return invalid(std::format("fps: expected a number from 1 to {}", kMaxFps));
    }
    if (track.shots.empty()) {
        return invalid("shots: expected at least one");
    }
    for (std::size_t s = 0; s < track.shots.size(); ++s) {
        const CameraTrack::Shot& shot = track.shots[s];
        for (const auto& [name, member] : kIntensities) {
            const float value = (shot.post.*member).value_or(0.0F);
            if (!within(value, 0.0, 1.0)) {
                return invalid(std::format("shots[{}].post.{}: expected 0 to 1", s, name));
            }
        }
        if (shot.sun) {
            if (auto valid = validateLight(shot.sun->light); !valid) {
                return invalid(std::format("shots[{}].sun: {}", s, valid.error().message));
            }
        }
        if (shot.frames.empty()) {
            return invalid(std::format("shots[{}].frames: expected at least one", s));
        }
        for (std::size_t i = 0; i < shot.frames.size(); ++i) {
            if (auto valid = validateCamera(shot.frames[i]); !valid) {
                return invalid(
                    std::format("shots[{}].frames[{}]: {}", s, i, valid.error().message));
            }
        }
    }
    return {};
}

[[nodiscard]] Result<Camera> parseCamera(const yyjson_val* json, std::string path) {
    Object o{.json = json, .path = std::move(path), .error = {}};
    const auto position = o.numbers<3>("position");
    Camera camera{.position = {position[0], position[1], position[2]},
                  .rotation = o.rotation(),
                  .verticalFov = o.real("verticalFov"),
                  .ev100 = o.real("ev100"),
                  .focalLength = o.real("focalLength"),
                  .fNumber = o.real("fNumber"),
                  .focusDistance = o.real("focusDistance"),
                  .shutterAngle = o.real("shutterAngle")};
    if (const yyjson_val* blades = yyjson_obj_get(json, "bladeCount")) {
        const std::uint64_t count = yyjson_get_uint(blades);
        if (!yyjson_is_uint(blades) || count > std::numeric_limits<std::uint32_t>::max()) {
            o.fail("bladeCount", "0 or 3 to 16");
        }
        camera.bladeCount = static_cast<std::uint32_t>(count);
    }
    if (yyjson_obj_get(json, "tiltShift") != nullptr) {
        const auto tilt = o.numbers<2>("tiltShift");
        camera.tiltShift = {static_cast<float>(tilt[0]), static_cast<float>(tilt[1])};
    }
    return o.error ? Result<Camera>(invalid(std::move(*o.error))) : camera;
}

[[nodiscard]] Result<CameraTrack::Post> parsePost(const yyjson_val* json, std::string path) {
    if (!yyjson_is_obj(json)) {
        return invalid(path + ": expected an object");
    }
    // Every member is optional, so only this check catches a misspelled one.
    if (const auto key = json::unknownKey(json, {"bloom", "flare", "glare", "vignette", "look"})) {
        return invalid(std::format("{}.{}: unknown", path, *key));
    }
    Object o{.json = json, .path = std::move(path), .error = {}};
    CameraTrack::Post post;
    for (const auto& [name, member] : kIntensities) {
        if (yyjson_obj_get(json, name) != nullptr) {
            post.*member = static_cast<float>(o.number(name, 0.0, 1.0));
        }
    }
    if (const yyjson_val* look = yyjson_obj_get(json, "look")) {
        if (yyjson_equals_str(look, "aces")) {
            post.look = renderer::DrtLook::Aces;
        } else if (yyjson_equals_str(look, "agx")) {
            post.look = renderer::DrtLook::Agx;
        } else {
            o.fail("look", "aces or agx");
        }
    }
    return o.error ? Result<CameraTrack::Post>(invalid(std::move(*o.error))) : post;
}

[[nodiscard]] Result<CameraTrack::Sun> parseSun(const yyjson_val* json, std::string path) {
    Object o{.json = json, .path = std::move(path), .error = {}};
    CameraTrack::Sun sun{.rotation = o.rotation(),
                         .light = {.kind = LightKind::Sun, .intensity = o.real("intensity")}};
    const auto color = o.numbers<3>("color");
    sun.light.color = {static_cast<float>(color[0]), static_cast<float>(color[1]),
                       static_cast<float>(color[2])};
    sun.light.angularRadius = o.real("angularRadius");
    return o.error ? Result<CameraTrack::Sun>(invalid(std::move(*o.error))) : sun;
}

[[nodiscard]] Result<CameraTrack::Shot> parseShot(const yyjson_val* json, const std::string& path) {
    CameraTrack::Shot shot;
    if (const yyjson_val* value = yyjson_obj_get(json, "post")) {
        const auto post = parsePost(value, path + ".post");
        if (!post) {
            return std::unexpected(post.error());
        }
        shot.post = *post;
    }
    if (const yyjson_val* value = yyjson_obj_get(json, "sun")) {
        const auto sun = parseSun(value, path + ".sun");
        if (!sun) {
            return std::unexpected(sun.error());
        }
        shot.sun = *sun;
    }
    const yyjson_val* frames = yyjson_obj_get(json, "frames");
    shot.frames.reserve(yyjson_arr_size(frames));
    yyjson_arr_iter each = yyjson_arr_iter_with(frames);
    while (const yyjson_val* frame = yyjson_arr_iter_next(&each)) {
        const auto camera =
            parseCamera(frame, std::format("{}.frames[{}]", path, shot.frames.size()));
        if (!camera) {
            return std::unexpected(camera.error());
        }
        shot.frames.push_back(*camera);
    }
    return shot;
}

template <typename T, typename F>
void writeOptional(BinaryWriter& out, const std::optional<T>& value, const F& write) {
    out.u8(value ? 1 : 0);
    if (value) {
        write(*value);
    }
}

} // namespace

Result<CameraTrack> parseCameraTrack(std::string_view json) {
    const auto doc = json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    const yyjson_val* version = yyjson_obj_get(root, "version");
    if (!yyjson_is_uint(version) || yyjson_get_uint(version) != 1) {
        return invalid("track.version: expected 1");
    }
    CameraTrack track;
    if (yyjson_obj_get(root, "fps") != nullptr) {
        Object o{.json = root, .path = "track", .error = {}};
        track.fps = o.number("fps", 1.0, kMaxFps);
        if (o.error) {
            return invalid(std::move(*o.error));
        }
    }
    const yyjson_val* shots = yyjson_obj_get(root, "shots");
    yyjson_arr_iter each = yyjson_arr_iter_with(shots);
    while (const yyjson_val* entry = yyjson_arr_iter_next(&each)) {
        auto shot = parseShot(entry, std::format("shots[{}]", track.shots.size()));
        if (!shot) {
            return std::unexpected(shot.error());
        }
        track.shots.push_back(std::move(*shot));
    }
    return validate(track).transform([&] { return std::move(track); });
}

std::vector<std::byte> writeCameraTrack(const CameraTrack& track) {
    BinaryWriter out;
    out.u32(kMagic);
    out.u32(kVersion);
    out.f64(track.fps);
    out.u32(static_cast<std::uint32_t>(track.shots.size()));
    for (const CameraTrack::Shot& shot : track.shots) {
        for (const auto& [name, member] : kIntensities) {
            writeOptional(out, shot.post.*member, [&out](float value) { out.f32(value); });
        }
        writeOptional(out, shot.post.look,
                      [&out](renderer::DrtLook look) { out.u8(static_cast<std::uint8_t>(look)); });
        writeOptional(out, shot.sun, [&out](const CameraTrack::Sun& sun) {
            out.f32(sun.rotation.x);
            out.f32(sun.rotation.y);
            out.f32(sun.rotation.z);
            out.f32(sun.rotation.w);
            write(out, sun.light);
        });
        out.u32(static_cast<std::uint32_t>(shot.frames.size()));
        for (const Camera& camera : shot.frames) {
            write(out, camera);
        }
    }
    return out.take();
}

Result<CameraTrack> readCameraTrack(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    const std::uint32_t magic = in.u32();
    if (magic != kMagic || in.u32() != kVersion) {
        return invalid("not a .ktrack of this version (re-cook the source)");
    }
    CameraTrack track{.fps = in.f64()};
    // An overrun turns ok() false, which ends both loops whatever the counts say.
    for (std::uint32_t shots = in.u32(); shots > 0 && in.ok(); --shots) {
        CameraTrack::Shot& shot = track.shots.emplace_back();
        for (const auto& [name, member] : kIntensities) {
            if (in.u8() != 0) {
                shot.post.*member = in.f32();
            }
        }
        if (in.u8() != 0) {
            const std::uint8_t look = in.u8();
            if (look > static_cast<std::uint8_t>(renderer::DrtLook::Agx)) {
                in.fail();
            }
            shot.post.look = static_cast<renderer::DrtLook>(look);
        }
        if (in.u8() != 0) {
            CameraTrack::Sun& sun = shot.sun.emplace();
            sun.rotation.x = in.f32();
            sun.rotation.y = in.f32();
            sun.rotation.z = in.f32();
            sun.rotation.w = in.f32();
            read(in, sun.light);
        }
        for (std::uint32_t frames = in.u32(); frames > 0 && in.ok(); --frames) {
            read(in, shot.frames.emplace_back());
        }
    }
    if (!in.ok() || in.remaining() != 0) {
        return invalid("corrupt .ktrack");
    }
    return validate(track).transform([&] { return std::move(track); });
}

} // namespace kagami::runtime
