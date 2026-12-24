// SPDX-License-Identifier: Apache-2.0
#include "self_test.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/save_files.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <functional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace kagami::diorama {
namespace {

constexpr platform::Extent kExtent{640, 360};
constexpr std::uint64_t kTickNanoseconds = 1'000'000'000 / runtime::World::kTicksPerSecond;
constexpr std::size_t kSamplesPerTick = std::size_t{2} * 48'000 / runtime::World::kTicksPerSecond;

[[nodiscard]] Result<void> renderTick(Game& game, renderer::Readback readbacks) {
    return game.assets->loadPrefabs(*game.renderer, *game.library)
        .and_then([&] { return game.device->beginFrame(); })
        .and_then([&] {
            return renderWorld(game, {.extent = kExtent, .readbacks = readbacks}, 1.0,
                               kTickNanoseconds);
        });
}

/// Of the last tick that was rendered with Readback::Display.
[[nodiscard]] Result<void> checkImage(Game& game) {
    const auto frame = game.renderer->readback();
    if (!frame) {
        return std::unexpected(frame.error());
    }
    if (std::ranges::adjacent_find(frame->display, std::not_equal_to{}) == frame->display.end()) {
        return makeError(ErrorCode::Internal, "the image has only one color");
    }
    return {};
}

[[nodiscard]] Result<void> playTicks(Game& game, runtime::AudioPlayer& player) {
    const std::uint64_t ticks =
        game.track ? game.track->ticks() : std::uint64_t{runtime::World::kTicksPerSecond};
    std::vector<float> samples(kSamplesPerTick);
    game.levels.update(*game.world, *game.assets, *game.renderer, kLoadAtOnce);
    for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
        applyInput(game, 0);
        game.world->tick();
        game.levels.update(*game.world, *game.assets, *game.renderer, kLoadAtOnce);
        const auto readbacks =
            tick == ticks ? renderer::Readback::Display : renderer::Readback::None;
        if (auto rendered = renderTick(game, readbacks); !rendered) {
            return rendered;
        }
        player.update(*game.world, *game.assets, {}, kTickNanoseconds);
        player.render(samples);
        if (!std::ranges::all_of(samples, [](float sample) { return std::isfinite(sample); })) {
            return makeError(ErrorCode::Internal, std::format("bad sound at tick {}", tick));
        }
    }
    return checkImage(game);
}

/// Removed with everything in it at the end of the scope.
class TemporaryDirectory {
public:
    [[nodiscard]] static Result<TemporaryDirectory> create() {
        std::error_code error;
        const auto base = std::filesystem::temp_directory_path(error);
        auto path = base / std::format("kagami-selftest-{}", platform::monotonicNanoseconds());
        if (error || !std::filesystem::create_directory(path, error)) {
            return makeError(ErrorCode::Io, "no temporary directory: " + error.message());
        }
        return TemporaryDirectory(std::move(path));
    }
    ~TemporaryDirectory() {
        if (!path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path_, ignored);
        }
    }
    TemporaryDirectory(TemporaryDirectory&& other) noexcept
        : path_(std::exchange(other.path_, {})) {}
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(TemporaryDirectory&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    explicit TemporaryDirectory(std::filesystem::path path) : path_(std::move(path)) {}

    std::filesystem::path path_;
};

/// The state of the game after a way through a file and another world.
[[nodiscard]] Result<runtime::SavedState> saveAndLoad(const Game& game,
                                                      const runtime::SavedState& state) {
    const auto directory = TemporaryDirectory::create();
    if (!directory) {
        return std::unexpected(directory.error());
    }
    const runtime::SaveSlots slots(directory->path(), std::string(kApplicationId));
    if (auto written = slots.write("selftest", {.about = {}, .state = state}); !written) {
        return std::unexpected(written.error());
    }
    const auto slot = slots.read("selftest");
    if (!slot) {
        return std::unexpected(slot.error());
    }
    if (!slot->save) {
        return makeError(ErrorCode::Io, slot->problem);
    }
    const runtime::SavedState& loaded = slot->save->state;
    auto world = runtime::World::create(runtime::Registry{}, game.jobs.get(), game.library.get());
    if (!world) {
        return std::unexpected(world.error());
    }
    return world->apply(runtime::LoadLevel{.scene = loaded.level, .keep = {}})
        .and_then([&](const auto&) { return world->apply(runtime::RestoreState{loaded}); })
        .and_then([&](const auto&) { return world->saveState(); });
}

/// Loading normalizes rotations again, which can change their last bits.
[[nodiscard]] bool sameTransform(const runtime::Transform& a, const runtime::Transform& b) {
    const auto near = [](float x, float y) { return std::abs(x - y) <= 1e-6F; };
    const Quat& p = a.rotation;
    const Quat& q = b.rotation;
    return a.position == b.position && a.scale == b.scale && near(p.x, q.x) && near(p.y, q.y) &&
           near(p.z, q.z) && near(p.w, q.w);
}

[[nodiscard]] bool sameEntity(const runtime::SavedEntity& a, const runtime::SavedEntity& b) {
    const auto equal = [](const auto& x, const auto& y, const auto& same) {
        return x.has_value() == y.has_value() && (!x || !y || same(*x, *y));
    };
    return a.key == b.key && equal(a.transform, b.transform, sameTransform) &&
           equal(a.state, b.state,
                 [](const auto& x, const auto& y) { return x.values == y.values; });
}

[[nodiscard]] Result<void> checkSave(const Game& game) {
    const auto state = game.world->saveState();
    if (!state) {
        return std::unexpected(state.error());
    }
    return saveAndLoad(game, *state).and_then([&](const runtime::SavedState& again) {
        const bool same = again.level == state->level && again.removed == state->removed &&
                          std::ranges::equal(again.entities, state->entities, sameEntity);
        return same ? Result<void>{}
                    : makeError(ErrorCode::Internal, "a saved game changes when it is loaded");
    });
}

[[nodiscard]] Result<void> checkErrors(const Game& game) {
    const auto& scripts = game.world->scriptErrors();
    if (!scripts.empty()) {
        return makeError(ErrorCode::Internal, "script: " + scripts.front().message);
    }
    if (loggedErrors() != 0) {
        return makeError(ErrorCode::Internal, "there are errors in the log");
    }
    return {};
}

} // namespace

Result<void> selfTest(Game& game, const Setup& setup) {
    auto player = platform::readFile(setup.hrtf).and_then([&](const std::vector<std::byte>& hrtf) {
        return runtime::AudioPlayer::create(hrtf, game.jobs.get());
    });
    if (!player) {
        return std::unexpected(player.error());
    }
    return playTicks(game, *player)
        .and_then([&] {
            logInfo("self-test: state hash {:016x} after {} ticks", game.world->stateHash(),
                    game.world->tickIndex());
            return checkSave(game);
        })
        .and_then([&] { return checkErrors(game); })
        .and_then([&] { return game.device->waitIdle(); })
        .transform([] { logInfo("self-test: passed"); });
}

} // namespace kagami::diorama
