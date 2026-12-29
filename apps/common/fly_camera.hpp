// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/input.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <utility>

namespace kagami::app {

/// Free-fly camera of a window. It overrides the rendered view without
/// touching the scene camera, so the state hash, journal and MCP perception stay unaffected.
/// It re-syncs to the scene camera whenever that changes (e.g. `view_set_camera`).
///
/// Controls: hold the right mouse button and move to look; W/A/S/D move, Q/E down/up,
/// Shift moves faster; mouse wheel adjusts EV100; R returns to the scene camera.
class FlyCamera {
public:
    /// Held-input slots, indexed into `held_`.
    enum class Held : std::uint8_t { Forward, Back, Left, Right, Down, Up, Fast, Look, Count };

    void handle(const platform::WindowEvent& event);
    /// Returns to the scene camera, as R does.
    void reset() { resetRequested_ = true; }
    /// Shows all of this sphere, from the same direction as now.
    void frame(const Vec3d& center, double radius) { framed_ = {center, radius}; }
    /// Moves the view by the input since the last call. True if it is another one now.
    bool update(const runtime::Camera& scene, std::uint64_t nowNs);
    [[nodiscard]] const renderer::CameraDesc& view() const { return view_; }
    /// Replaces the frame's camera and previous camera with the view and that of the last frame.
    void apply(renderer::FrameDesc& frame);

private:
    void resetTo(const runtime::Camera& scene);
    [[nodiscard]] bool& held(Held slot) { return held_.at(std::to_underlying(slot)); }

    std::optional<runtime::Camera> synced_; ///< Scene camera the view last re-synced to.
    std::optional<renderer::CameraDesc> previous_;
    renderer::CameraDesc view_;
    double yaw_ = 0.0;   ///< Radians about +Y; 0 looks down -Z.
    double pitch_ = 0.0; ///< Radians about +X.
    std::array<bool, std::to_underlying(Held::Count)> held_{};
    std::optional<std::array<double, 2>> pointer_;
    std::array<double, 2> lookDelta_{0.0, 0.0};
    double evDelta_ = 0.0;
    bool resetRequested_ = false;
    std::optional<std::pair<Vec3d, double>> framed_; ///< For the next update().
    std::uint64_t lastNs_ = 0;
};

} // namespace kagami::app
