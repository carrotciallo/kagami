// SPDX-License-Identifier: Apache-2.0
#include "cooker.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/json.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using namespace kagami;
using runtime::cooked::AssetType;

void checkRock(const runtime::CookedMesh& mesh) {
    struct Edge {
        int count = 0;
        int direction = 0;
    };
    std::unordered_map<std::uint64_t, Edge> edges;
    const auto pos = [&](std::uint32_t index) {
        const auto& p = mesh.vertices.at(index).position;
        return Vec3{p.x, p.y, p.z};
    };
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
        const std::array face{mesh.indices[i], mesh.indices[i + 1], mesh.indices[i + 2]};
        const Vec3 normal = cross(pos(face[1]) - pos(face[0]), pos(face[2]) - pos(face[0]));
        REQUIRE(dot(normal, normal) > 0.0F);
        for (std::size_t j = 0; j < face.size(); ++j) {
            const auto a = face[j];
            const auto b = face[(j + 1) % face.size()];
            auto& edge = edges[(std::uint64_t{std::min(a, b)} << 32U) | std::max(a, b)];
            ++edge.count;
            edge.direction += a < b ? 1 : -1;
        }
    }
    for (const auto& [key, edge] : edges) {
        CAPTURE(key);
        REQUIRE(edge.count == 2);
        REQUIRE(edge.direction == 0);
    }
}

std::vector<std::byte> read(const std::filesystem::path& file) {
    CAPTURE(file.string());
    auto bytes = platform::readFile(file);
    REQUIRE(bytes.has_value());
    return std::move(*bytes);
}

void checkCameras(std::span<const std::byte> bytes) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): view UTF-8 bytes as chars.
    const auto* text = reinterpret_cast<const char*>(bytes.data());
    auto doc = json::read({text, bytes.size()});
    REQUIRE(doc.has_value());
    const auto* root = yyjson_doc_get_root(doc->get());
    CHECK(yyjson_arr_size(yyjson_obj_get(root, "walk")) == 2000);
    CHECK(yyjson_arr_size(yyjson_obj_get(root, "teleport")) == 8);
    const auto* spin = yyjson_obj_get(root, "spin");
    REQUIRE(yyjson_arr_size(spin) == 3);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(yyjson_arr_size(yyjson_arr_get(spin, i)) == 240);
    }
}

void checkScene(const std::filesystem::path& dir, const runtime::Manifest& manifest) {
    const auto* entry = manifest.findByName("stress7b");
    REQUIRE(entry != nullptr);
    auto scene = runtime::readCookedScene(read(dir / runtime::Manifest::pathOf(*entry)));
    REQUIRE(scene.has_value());
    std::map<Guid, bool> lamps;
    for (const auto& item : manifest.entries) {
        if (item.type != AssetType::Model) {
            continue;
        }
        auto model = runtime::readCookedModel(read(dir / runtime::Manifest::pathOf(item)));
        REQUIRE(model.has_value());
        lamps.emplace(item.guid, model->materials.at(0).emissive.x > 0);
    }
    std::uint32_t instances = 0;
    std::uint32_t emissive = 0;
    scene->each<const runtime::Model>([&](runtime::Entity, const runtime::Model& model) {
        ++instances;
        REQUIRE(lamps.contains(model.asset));
        if (lamps.at(model.asset)) {
            ++emissive;
        }
    });
    CHECK(instances == 200);
    CHECK(emissive == 4);
}

void checkAssets(const std::filesystem::path& dir, const runtime::Manifest& manifest) {
    std::uint64_t triangles = 0;
    std::set<std::string> meshes;
    std::set<std::string> textures;
    std::uint32_t rocks = 0;
    for (const auto& entry : manifest.entries) {
        const auto path = runtime::Manifest::pathOf(entry);
        if (entry.type == AssetType::Mesh) {
            REQUIRE(meshes.emplace(path).second);
            auto mesh = runtime::readCookedMesh(read(dir / path));
            REQUIRE(mesh.has_value());
            const auto count = mesh->indices.size() / 3;
            triangles += count;
            if (count == 1280) {
                checkRock(*mesh);
                ++rocks;
            } else {
                CHECK(count == 3200);
            }
        }
        if (entry.type == AssetType::Texture) {
            REQUIRE(textures.emplace(path).second);
            auto texture = runtime::readKtx2(read(dir / path));
            REQUIRE(texture.has_value());
            CHECK(texture->width == 32);
            CHECK(texture->height == 32);
            CHECK(texture->levels.size() == 6);
            CHECK(texture->format == (runtime::Manifest::nameOf(entry).ends_with("/base_color")
                                          ? runtime::TextureFormat::Bc7Srgb
                                          : runtime::TextureFormat::Bc7Unorm));
        }
    }
    CHECK(meshes.size() == 40);
    CHECK(rocks == 10);
    CHECK(textures.size() == 120);
    CHECK(triangles == 108800);
}

} // namespace

TEST_CASE("Stress-7b small recipe cooks deterministically") {
    const kagami::test::ScratchDir scratch("stress7b");
    const auto source = scratch.path() / "source";
    std::filesystem::create_directory(source);
    const auto write = [&](std::string_view filename, std::string_view text) {
        REQUIRE(platform::writeFileAtomic(source / filename, std::as_bytes(std::span(text))));
    };
    write("stress7b.stress7b.json", R"({"seed":730206,"scale":"small"})");
    write("stress7b.stress7b.json.meta.json", R"({"guid":"3eb0cf2f-9d3e-4c13-a789-bd28da6c730b"})");

    const auto first = scratch.path() / "first";
    const auto second = scratch.path() / "second";
    for (const auto& out : {first, second}) {
        auto cooker =
            cooker::Cooker::open({.sourceRoot = source, .outDir = out, .searchPaths = {}});
        REQUIRE(cooker.has_value());
        auto stats = cooker->cookAll();
        REQUIRE(stats.has_value());
        CHECK(stats->misses == 1);
        CHECK(stats->failed == 0);
    }
    std::size_t files = 0;
    for (const auto& file : std::filesystem::recursive_directory_iterator(first)) {
        if (file.is_regular_file()) {
            auto relative = file.path().lexically_relative(first);
            CAPTURE(relative.string());
            REQUIRE(read(file.path()) == read(second / relative));
            ++files;
        }
    }
    CHECK(files == 205); // 40 meshes, 120 textures, 41 models, scene and three sidecars.
    auto manifest = runtime::readManifest(read(first / "manifest.bin"));
    REQUIRE(manifest.has_value());
    checkAssets(first, *manifest);
    checkScene(first, *manifest);
    checkCameras(read(first / "stress7b.cameras.json"));
}
