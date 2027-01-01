// SPDX-License-Identifier: Apache-2.0
#include "plan.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/core/json.hpp>

#include <yyjson.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <format>

namespace kagami::bench {
namespace {

constexpr std::uint32_t kMaxTicks = 36'000;

/// Reads the members of one object; the first that is wrong is the error of all.
struct Reader {
    yyjson_val* object;
    std::string where;
    std::string error;

    [[nodiscard]] yyjson_val* get(const char* name) const { return yyjson_obj_get(object, name); }
    void fail(std::string_view name) {
        if (error.empty()) {
            error = std::format("{}: bad or missing \"{}\"", where, name);
        }
    }
    void text(const char* name, std::string& out) {
        yyjson_val const* value = get(name);
        if (!yyjson_is_str(value)) {
            fail(name);
            return;
        }
        out.assign(yyjson_get_str(value), yyjson_get_len(value));
    }
    void ticks(const char* name, std::uint32_t& out) {
        yyjson_val const* value = get(name);
        if (!yyjson_is_uint(value) || yyjson_get_uint(value) > kMaxTicks) {
            fail(name);
            return;
        }
        out = static_cast<std::uint32_t>(yyjson_get_uint(value));
    }
    void number(const char* name, float& out) {
        yyjson_val const* value = get(name);
        if (!yyjson_is_num(value)) {
            fail(name);
            return;
        }
        out = static_cast<float>(yyjson_get_num(value));
    }
    template <std::size_t N>
    [[nodiscard]] std::array<double, N> numbers(const char* name) {
        yyjson_val const* value = get(name);
        std::array<double, N> out{};
        if (!yyjson_is_arr(value) || yyjson_arr_size(value) != N) {
            fail(name);
            return out;
        }
        for (std::size_t i = 0; i < N; ++i) {
            yyjson_val const* item = yyjson_arr_get(value, i);
            if (!yyjson_is_num(item)) {
                fail(name);
            }
            out.at(i) = yyjson_get_num(item);
        }
        return out;
    }
    void only(std::initializer_list<std::string_view> allowed) {
        if (const auto key = json::unknownKey(object, allowed); key && error.empty()) {
            error = std::format("{}: unknown \"{}\"", where, *key);
        }
    }
};

[[nodiscard]] Region readRegion(Reader& test, yyjson_val* value) {
    Reader in{.object = value, .where = test.where + " region", .error = {}};
    Region region;
    in.only(
        {"name", "rect", "flicker", "boiling", "blotch", "error", "outline", "trail", "detail"});
    in.text("name", region.name);
    const auto rect = in.numbers<4>("rect");
    std::ranges::transform(rect, region.rect.begin(),
                           [](double v) { return static_cast<float>(v); });
    const auto& r = region.rect;
    if (r[0] < 0.0F || r[0] >= r[2] || r[2] > 1.0F || r[1] < 0.0F || r[1] >= r[3] || r[3] > 1.0F) {
        in.fail("rect");
    }
    for (std::size_t i = 0; i < kMetricCount; ++i) {
        const char* name = kMetricNames.at(i).data(); // A literal, so it ends with a null.
        if (in.get(name) != nullptr) {
            in.number(name, region.limits.at(i).emplace());
        }
    }
    if (test.error.empty()) {
        test.error = in.error;
    }
    return region;
}

[[nodiscard]] Result<Test> readTest(yyjson_val* value, std::size_t index) {
    Test test;
    Reader in{.object = value, .where = std::format("test {}", index), .error = {}};
    in.only({"name", "title", "shows", "input", "start", "ticks", "ev100", "fov", "camera",
             "images", "regions"});
    in.text("name", test.name);
    in.where = test.name.empty() ? in.where : test.name;
    if (!std::ranges::all_of(test.name, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        })) {
        in.fail("name"); // It names files.
    }
    in.text("title", test.title);
    in.text("shows", test.shows);
    in.ticks("start", test.start);
    if (test.start < kWarmFrames) {
        in.fail("start");
    }
    in.ticks("ticks", test.ticks);
    in.number("ev100", test.ev100);
    in.number("fov", test.verticalFov);
    const auto images = in.numbers<2>("images");
    test.imagesFrom = static_cast<std::uint32_t>(std::clamp(images[0], 0.0, 1.0 * kMaxTicks));
    test.images = static_cast<std::uint32_t>(std::clamp(images[1], 0.0, 64.0));
    if (test.images < 2 || test.imagesFrom + test.images > test.ticks) {
        in.fail("images");
    }
    if (yyjson_val const* input = in.get("input"); yyjson_is_arr(input)) {
        char* text = yyjson_val_write(input, YYJSON_WRITE_NOFLAG, nullptr);
        test.input = std::format(R"({{"steps": {}}})", text == nullptr ? "" : text);
        std::free(text); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory):
                         // yyjson allocates with malloc.
    } else {
        in.fail("input");
    }
    yyjson_val const* camera = in.get("camera");
    for (std::size_t i = 0; i < yyjson_arr_size(camera); ++i) {
        Reader key{.object = yyjson_arr_get(camera, i), .where = in.where + " camera", .error = {}};
        key.only({"tick", "eye", "target"});
        CameraKey k;
        key.ticks("tick", k.tick);
        const auto eye = key.numbers<3>("eye");
        const auto target = key.numbers<3>("target");
        k.eye = {eye[0], eye[1], eye[2]};
        k.target = {target[0], target[1], target[2]};
        if (!test.camera.empty() && k.tick <= test.camera.back().tick) {
            key.fail("tick");
        }
        if (in.error.empty()) {
            in.error = key.error;
        }
        test.camera.push_back(k);
    }
    if (test.camera.empty()) {
        in.fail("camera");
    }
    yyjson_val const* regions = in.get("regions");
    for (std::size_t i = 0; i < yyjson_arr_size(regions); ++i) {
        test.regions.push_back(readRegion(in, yyjson_arr_get(regions, i)));
    }
    if (!in.error.empty()) {
        return makeError(ErrorCode::InvalidArgument, in.error);
    }
    // The limits, the texts and the frames after the last image do not change a reference.
    std::string key = std::format("{} {} {} {} {} {}", test.input, test.start, test.ev100,
                                  test.verticalFov, test.imagesFrom, test.images);
    for (const CameraKey& k : test.camera) {
        key += std::format(" {} {} {} {} {} {} {}", k.tick, k.eye.x, k.eye.y, k.eye.z, k.target.x,
                           k.target.y, k.target.z);
    }
    test.id = toHex(hash128(key));
    return test;
}

} // namespace

Result<Plan> parsePlan(std::string_view json) {
    auto doc = kagami::json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    Plan plan;
    Reader in{.object = yyjson_doc_get_root(doc->get()), .where = "plan", .error = {}};
    in.only({"schema_version", "title", "tests"});
    if (yyjson_get_uint(in.get("schema_version")) != 1) {
        in.fail("schema_version");
    }
    in.text("title", plan.title);
    if (yyjson_arr_size(in.get("tests")) == 0) {
        in.fail("tests");
    }
    if (!in.error.empty()) {
        return makeError(ErrorCode::InvalidArgument, in.error);
    }
    for (std::size_t i = 0; i < yyjson_arr_size(in.get("tests")); ++i) {
        auto test = readTest(yyjson_arr_get(in.get("tests"), i), i);
        if (!test) {
            return std::unexpected(test.error());
        }
        if (std::ranges::contains(plan.tests, test->name, &Test::name)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("two tests are called \"{}\"", test->name));
        }
        plan.tests.push_back(std::move(*test));
    }
    return plan;
}

renderer::CameraDesc cameraAt(const Test& test, std::int64_t tick) {
    const auto after = std::ranges::find_if(
        test.camera, [tick](const CameraKey& k) { return std::int64_t{k.tick} > tick; });
    CameraKey key = after == test.camera.begin() ? *after : *(after - 1);
    if (after != test.camera.begin() && after != test.camera.end()) {
        const double t = static_cast<double>(tick - key.tick) / (after->tick - key.tick);
        const auto mix = [t](const Vec3d& a, const Vec3d& b) {
            return Vec3d{std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t), std::lerp(a.z, b.z, t)};
        };
        key.eye = mix(key.eye, after->eye);
        key.target = mix(key.target, after->target);
    }
    const double x = key.target.x - key.eye.x;
    const double y = key.target.y - key.eye.y;
    const double z = key.target.z - key.eye.z;
    const auto yaw = static_cast<float>(std::atan2(-x, -z) / 2);
    const auto pitch = static_cast<float>(std::atan2(y, std::hypot(x, z)) / 2);
    return {.position = key.eye,
            .rotation = Quat{0.0F, std::sin(yaw), 0.0F, std::cos(yaw)} *
                        Quat{std::sin(pitch), 0.0F, 0.0F, std::cos(pitch)},
            .verticalFov = test.verticalFov,
            .ev100 = test.ev100};
}

} // namespace kagami::bench
