// SPDX-License-Identifier: Apache-2.0
#pragma once

// The engine with a game, and one play of that game under the camera of a test.

#include "package.hpp"
#include "plan.hpp"
#include "play_session.hpp"
#include "run.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <memory>

namespace kagami::bench {

inline constexpr std::uint64_t kTickNs = 1'000'000'000 / runtime::World::kTicksPerSecond;

struct Machine {
    Options options;
    exporter::GameDescription game;
    std::unique_ptr<JobSystem> jobs;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;
    std::unique_ptr<runtime::AssetLibrary> assets;
    std::unique_ptr<runtime::SimulationLibrary> library;
};
[[nodiscard]] Result<std::unique_ptr<Machine>> openMachine(const Options& options,
                                                           bool presentation = false);

/// The machine and the test outlive it.
struct Play {
    Machine* machine;
    const Test* test;
    std::unique_ptr<player::PlaySession> session;
    runtime::FrameBuilder builder;
    std::int64_t tick; ///< After the start of the test.

    /// Runs the game for a tick.
    [[nodiscard]] Result<void> step();
    /// Runs the game to `to` without a picture.
    [[nodiscard]] Result<void> skipTo(std::int64_t to);
    /// A frame with the settings of a player. The last one was of the tick `before`.
    [[nodiscard]] Result<void> render(renderer::Accumulation accumulation, bool reset,
                                      const renderer::FrameTarget& target, std::int64_t before);
};
[[nodiscard]] Result<Play> play(Machine& machine, const Test& test);

} // namespace kagami::bench
