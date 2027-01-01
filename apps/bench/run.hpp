// SPDX-License-Identifier: Apache-2.0
#pragma once

// Plays the tests of a plan (docs/bench.md §2): the game runs as kagami_player runs it, one tick
// per frame and as fast as the GPU goes, under the camera of the test.

#include "metrics.hpp"
#include "plan.hpp"

#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace kagami::bench {

struct Options {
    std::string game; ///< Empty: game.json of the assets.
    std::string assets;
    std::string shaders;
    std::string plan;
    std::filesystem::path out;
    std::filesystem::path references;
    std::vector<std::string> only; ///< Names of tests; empty: all.
    std::uint32_t width = 3840;
    std::uint32_t height = 2160;
    std::uint32_t samples = 2048; ///< Of a reference; 0: none.
    renderer::QualityTier quality = renderer::QualityTier::High;
    renderer::Upscaler upscaler = renderer::Upscaler::Oidn;
    float scale = 0.0F; ///< 0: follows `fps`.
    float fps = 60.0F;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    bool watch = false; ///< watch.hpp instead of run().
};

/// RGBA8.
struct Picture {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> pixels;
};

struct RegionResult {
    Region region;
    std::array<std::optional<float>, kMetricCount> values;
    Picture strip; ///< At full size, side by side: the reference, if any, and three of the frames.
};

struct TestResult {
    std::string name;
    std::string title;
    std::string shows;
    std::vector<double> frameMs; ///< From frame to frame.
    std::vector<double> gpuMs;   ///< From the first pass of a frame to its last.
    std::map<std::string, std::vector<double>> passMs;
    float leastScale = 1.0F;
    float mostScale = 0.0F;
    std::uint64_t memory = 0;    ///< Bytes of device memory in use, at most.
    std::uint32_t triangles = 0; ///< Of all instances.
    std::uint32_t meshlets = 0;  ///< Drawn, at most.
    std::vector<RegionResult> regions;
    Picture image;     ///< The last of the frames that were read back.
    Picture reference; ///< Empty without one.
    Picture change;    ///< Where blocks changed over the frames, white from 5 % on.
};

struct Results {
    std::string adapter;
    std::string driver;
    std::vector<TestResult> tests;
};

[[nodiscard]] Result<Results> run(const Options& options, const Plan& plan);

} // namespace kagami::bench
