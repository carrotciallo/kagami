// SPDX-License-Identifier: Apache-2.0
#include "scene_file.hpp"

#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace rt = kagami::runtime;
using kagami::editor::SceneFile;

constexpr std::string_view kScene =
    "{\"schema_version\": 33, \"entities\": [ {\"id\": 1,\r\n \"components\": {}} ]}\n\n";

void write(const std::filesystem::path& path, std::string_view text) {
    REQUIRE(kagami::platform::writeFileAtomic(path, std::as_bytes(std::span(text))).has_value());
}
[[nodiscard]] std::string read(const std::filesystem::path& path) {
    const auto bytes = kagami::platform::readFile(path);
    REQUIRE(bytes.has_value());
    std::string text;
    for (const std::byte b : *bytes) {
        text += std::to_integer<char>(b);
    }
    return text;
}

TEST_CASE("Scene files: saving writes the document, and notices the work of others") {
    const auto directory = std::filesystem::temp_directory_path() / "kagami-scene-file" /
                           std::to_string(kagami::platform::monotonicNanoseconds());
    std::filesystem::create_directories(directory);
    const auto path = directory / "a.scene.json";
    CHECK_FALSE(SceneFile::open(path, {}).has_value());
    write(path, "{}");
    const auto broken = SceneFile::open(path, {});
    REQUIRE_FALSE(broken.has_value());
    CHECK(broken.error().message.contains("a.scene.json"));

    write(path, kScene);
    auto file = SceneFile::open(path, {});
    REQUIRE(file.has_value());
    REQUIRE(file->save().has_value());
    CHECK(read(path) == kScene);

    auto world = rt::World::create(file->document().scene());
    REQUIRE(world.has_value());
    REQUIRE(file->document().apply(*world, {.name = "new"}, {.created = 1}).has_value());
    CHECK(file->document().modified());
    CHECK_FALSE(file->changedOutside());
    REQUIRE(file->save().has_value());
    CHECK_FALSE(file->document().modified());
    CHECK_FALSE(file->changedOutside());
    CHECK(read(path) == file->document().text());
    CHECK(read(path) != kScene);

    write(path, kScene);
    CHECK(file->changedOutside());
    std::filesystem::remove(path);
    CHECK(file->changedOutside());
    REQUIRE(file->save().has_value()); // The owner may still want it.
    CHECK_FALSE(file->changedOutside());

    CHECK_FALSE(file->restore("{}").has_value());
    const std::string newer = file->document().text();
    REQUIRE(file->restore(std::string(kScene)).has_value());
    CHECK(file->document().text() == kScene);
    CHECK(file->document().modified());
    CHECK_FALSE(file->changedOutside());
    CHECK(read(path) == newer);
    std::filesystem::remove_all(directory);
}

} // namespace
