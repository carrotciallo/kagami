// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <functional>

namespace kagami::app {

/// Unattended playback stops at the first failed tick, even if the world was manually paused.
[[nodiscard]] inline Result<void> tickChecked(runtime::World& world) {
    world.tick();
    if (world.physicsError()) {
        return std::unexpected(*world.physicsError());
    }
    return {};
}

/// The window's physics stop is independent of menu pause. Only loading a new game clears it.
class PhysicsStop {
public:
    [[nodiscard]] bool stopped() const noexcept { return stopped_; }
    void reset() noexcept { stopped_ = false; }

    /// Returns true once, on the frame that encounters the failure.
    [[nodiscard]] bool advance(runtime::World& world, bool menuOpen, std::uint64_t elapsed,
                               const std::function<void(std::uint64_t)>& beforeTick) {
        world.setPaused(menuOpen || stopped_);
        if (world.advance(elapsed, beforeTick) != 0 && world.physicsError()) {
            stopped_ = true;
            return true;
        }
        return false;
    }

private:
    bool stopped_ = false;
};

} // namespace kagami::app
