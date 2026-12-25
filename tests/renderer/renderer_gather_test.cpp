// SPDX-License-Identifier: Apache-2.0
// #359: the CPU material record arrays follow mutations, including freed handle slots.

#include "renderer_fixtures.hpp"
#include "renderer_test_access.hpp"

#include <kagami/core/hash.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

void checkTables(const renderer::Renderer& r) {
    std::vector<gpu::MaterialRecord> records;
    std::vector<gpu::MaterialExtension> extensions;
    renderer::RendererTestAccess::rebuildMaterialTables(r, records, extensions);
    const auto expected = std::pair{hash64(std::as_bytes(std::span(records))),
                                    hash64(std::as_bytes(std::span(extensions)))};
    CHECK(renderer::RendererTestAccess::materialHashes(r) == expected);
}

} // namespace

TEST_CASE("#359 material record tables follow mutation and handle reuse") {
    const RendererFixture f;
    const auto id = f.addMaterial({.metallic = 0.0F});
    const auto kept = f.addMaterial({.roughness = 0.5F});
    checkTables(*f.renderer);
    unwrap(f.renderer->updateMaterial(id, {.metallic = 1.0F, .clearcoat = 0.5F}),
           "update material");
    checkTables(*f.renderer);
    unwrap(f.renderer->removeMaterial(id), "remove material");
    checkTables(*f.renderer);
    CHECK(f.addMaterial({.metallic = 0.0F}).index() == id.index());
    CHECK(kept.index() != id.index());
    checkTables(*f.renderer);
}

TEST_CASE("#359 material table rebuild cost at 4000 materials" * doctest::test_suite("gpu-perf")) {
    const RendererFixture f;
    for (std::uint32_t i = 0; i < 4000; ++i) {
        static_cast<void>(f.addMaterial({.roughness = static_cast<float>(i) / 4000.0F}));
    }
    checkTables(*f.renderer);
    std::vector<gpu::MaterialRecord> records;
    std::vector<gpu::MaterialExtension> extensions;
    renderer::RendererTestAccess::rebuildMaterialTables(*f.renderer, records, extensions);
    std::array<double, 48> samples{};
    for (double& sample : samples) {
        const auto start = std::chrono::steady_clock::now();
        renderer::RendererTestAccess::rebuildMaterialTables(*f.renderer, records, extensions);
        sample = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                     .count();
    }
    std::ranges::sort(samples);
    MESSAGE("previous material gather 4000 median ms=" << samples[samples.size() / 2]);
    // With persistent records this loop is absent; the mapped scene copy remains unchanged.
    checkTables(*f.renderer);
}

} // namespace kagami::test
