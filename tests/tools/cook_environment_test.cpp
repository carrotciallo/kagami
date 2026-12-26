// SPDX-License-Identifier: Apache-2.0
// Environment maps (docs/data_model.md §4): the sampling table against the image, radiance beyond
// the half range, the .kenv format and what a cook publishes.
#include "cook_environment.hpp"
#include "cooker_fixtures.hpp"
#include "hdr_file.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/cooked.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <numbers>
#include <numeric>
#include <span>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;
constexpr std::uint32_t kColumns = gpu::kEnvironmentTableWidth;
constexpr std::uint32_t kRows = gpu::kEnvironmentTableHeight;

[[nodiscard]] double sumOf(std::span<const float> weights) {
    return std::accumulate(weights.begin(), weights.end(), 0.0);
}

} // namespace

TEST_CASE("the table of a uniform environment is its radiance times solid angle") {
    const auto map =
        cooker::cookEnvironment(hdrOf(64, 32, [](int, int) { return 1.99609375F; }), nullptr);
    REQUIRE(map.has_value());
    const std::vector<float>& weights = map->environment.weights;
    REQUIRE(weights.size() == std::size_t{kColumns} * kRows);
    CHECK(map->environment.radianceScale == doctest::Approx(1.99609375 / 65504.0));
    CHECK(sumOf(weights) * map->environment.radianceScale ==
          doctest::Approx(1.99609375 * 4.0 * std::numbers::pi).epsilon(1e-4));
    // Every cell of a row covers the same solid angle; the poles cover the least.
    CHECK(weights[0] == weights[kColumns - 1]);
    CHECK(weights[0] < 0.01F * weights[std::size_t{kRows / 2} * kColumns]);
    CHECK(map->image.width == 64);
    CHECK(map->image.levels.size() == 7);
}

TEST_CASE("the table follows a small sun across the seam of the image") {
    constexpr int kWidth = 1024;
    constexpr int kHeight = 512;
    // The last column, a third of the way down.
    const auto map = cooker::cookEnvironment(
        hdrOf(kWidth, kHeight,
              [](int x, int y) { return x == kWidth - 1 && y == 171 ? 5000.0F : 0.0F; }),
        nullptr);
    REQUIRE(map.has_value());
    const std::vector<float>& weights = map->environment.weights;
    const std::size_t row = 85 * std::size_t{kColumns};
    const std::size_t sun = row + kColumns - 1;
    CHECK(weights[sun] > 0.95F * std::ranges::max(weights));
    // Bilinear filtering spreads the texel into the first column of the image and the row below.
    CHECK(weights[row] > 0.0F);
    CHECK(weights[sun + kColumns] > 0.0F);
    CHECK(weights[row + 1] == 0.0F);
    CHECK(weights[sun - 1] == 0.0F);
    CHECK(std::ranges::count_if(weights, [](float weight) { return weight > 0.0F; }) == 4);
}

TEST_CASE("the image is scaled to end at the largest half") {
    const auto map = cooker::cookEnvironment(
        hdrOf(64, 32, [](int x, int y) { return x == 20 && y == 10 ? 261632.0F : 7.984375F; }),
        nullptr);
    REQUIRE(map.has_value());
    CHECK(map->environment.radianceScale == doctest::Approx(261632.0 / 65504.0));
    // The dim sky keeps its radiance once scaled back.
    CHECK(map->environment.weights.back() * map->environment.radianceScale ==
          doctest::Approx(7.984375 * (1.0 - std::cos(std::numbers::pi / kRows)) * 2.0 *
                          std::numbers::pi / kColumns)
              .epsilon(1e-3));
}

TEST_CASE("the alias table draws each cell in proportion to its weight") {
    std::vector<float> weights(std::size_t{kColumns} * kRows);
    for (std::size_t i = 0; i < weights.size(); ++i) {
        weights[i] = i % 7 == 0 ? 0.0F : static_cast<float>((i * 7919) % 1013) + 1.0F;
    }
    weights[70000] = 1.0e6F; // A sun.
    const double total = sumOf(weights);
    const std::vector<std::byte> bytes = renderer::environmentTable(weights);
    std::vector<float> texels(bytes.size() / sizeof(float));
    std::memcpy(texels.data(), bytes.data(), bytes.size());
    REQUIRE(texels.size() == weights.size() * 4);
    std::vector<double> drawn(weights.size());
    for (std::size_t i = 0; i < weights.size(); ++i) {
        const double keep = texels[i * 4];
        drawn[i] += keep;
        drawn[static_cast<std::size_t>(texels[(i * 4) + 1])] += 1.0 - keep;
    }
    double worst = 0.0;
    double covered = 0.0;
    for (std::size_t i = 0; i < weights.size(); ++i) {
        const double probability = weights[i] / total;
        worst = std::max(worst,
                         std::abs((drawn[i] / static_cast<double>(weights.size())) - probability));
        const std::size_t row = i / kColumns;
        const double solidAngle =
            (std::cos(static_cast<double>(row) * std::numbers::pi / kRows) -
             std::cos(static_cast<double>(row + 1) * std::numbers::pi / kRows)) *
            2.0 * std::numbers::pi / kColumns;
        covered += texels[(i * 4) + 2] * solidAngle;
    }
    CHECK(worst < 1.0e-9);
    CHECK(covered == doctest::Approx(1.0).epsilon(1e-5));
}

TEST_CASE("environment maps reject images they cannot light a scene with") {
    CHECK_FALSE(cooker::cookEnvironment(hdrOf(32, 32, [](int, int) { return 1.0F; }), nullptr));
    CHECK_FALSE(cooker::cookEnvironment(hdrOf(64, 32, [](int, int) { return 0.0F; }), nullptr));
    CHECK_FALSE(cooker::cookEnvironment(pngOf(8), nullptr));
}

TEST_CASE(".kenv files round-trip and reject corruption") {
    auto map = cooker::cookEnvironment(
        hdrOf(64, 32, [](int x, int) { return static_cast<float>(x); }), nullptr);
    REQUIRE(map.has_value());
    runtime::CookedEnvironment& environment = map->environment;
    environment.image = deriveGuid(Guid{}, "image");
    const std::vector<std::byte> bytes = runtime::writeCookedEnvironment(environment);
    const auto read = runtime::readCookedEnvironment(bytes);
    REQUIRE(read.has_value());
    CHECK((read->image == environment.image));
    CHECK(read->radianceScale == environment.radianceScale);
    CHECK(read->weights == environment.weights);
    CHECK_FALSE(runtime::readCookedEnvironment(std::span(bytes).first(bytes.size() - 4)));
    std::vector<std::byte> longer = bytes;
    longer.push_back(std::byte{0});
    CHECK_FALSE(runtime::readCookedEnvironment(longer));
    for (const float bad :
         {-1.0F, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        runtime::CookedEnvironment broken = environment;
        broken.weights[100] = bad;
        CHECK_FALSE(runtime::readCookedEnvironment(runtime::writeCookedEnvironment(broken)));
    }
    std::ranges::fill(environment.weights, 0.0F);
    CHECK_FALSE(runtime::readCookedEnvironment(runtime::writeCookedEnvironment(environment)));
}

TEST_CASE("a cook publishes an environment map with its image") {
    const ScratchDir root("cook-environment");
    const std::filesystem::path source = root.path() / "source";
    const Guid sky = deriveGuid(Guid{}, "sky");
    std::filesystem::create_directories(source);
    REQUIRE(
        platform::writeFileAtomic(source / "sky.hdr", hdrOf(64, 32, [](int, int) { return 1.0F; }))
            .has_value());
    writeText(source / "sky.hdr.meta.json",
              std::format(R"({{"guid": "{}", "role": "environment"}})", toString(sky)));
    CHECK(cook(source, root.path() / "out").failed == 0);
    const runtime::Manifest manifest = readManifestAt(root.path() / "out");
    const runtime::cooked::ManifestEntry* entry = manifest.find(sky);
    REQUIRE(entry != nullptr);
    CHECK((entry->type == runtime::cooked::AssetType::Environment));
    const auto environment = runtime::readCookedEnvironment(artifactOf(root.path() / "out", sky));
    REQUIRE(environment.has_value());
    const auto dependencies = manifest.dependenciesOf(*entry);
    REQUIRE(dependencies.size() == 1);
    CHECK((dependencies[0] == environment->image));
    const runtime::cooked::ManifestEntry* image = manifest.find(environment->image);
    REQUIRE(image != nullptr);
    CHECK((image->type == runtime::cooked::AssetType::Texture));
}
