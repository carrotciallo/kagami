// SPDX-License-Identifier: Apache-2.0
#include "fly_camera.hpp"

#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <variant>

namespace kagami::app {
namespace {

constexpr double kWalkSpeed = 1.5;  ///< m/s
constexpr double kFastFactor = 4.0; ///< With Shift held.
constexpr double kLookRadiansPerPixel = 0.003;
constexpr double kPitchLimit = 1.55; ///< Just short of straight up/down.
constexpr double kEvPerNotch = 0.5;
constexpr double kMaxStepSeconds = 0.1; ///< Clamps hitches so the view never jumps.

struct Binding {
    platform::KeyCode key;
    FlyCamera::Held held;
};

constexpr std::array kBindings{
    Binding{platform::KeyCode::W, FlyCamera::Held::Forward},
    Binding{platform::KeyCode::S, FlyCamera::Held::Back},
    Binding{platform::KeyCode::A, FlyCamera::Held::Left},
    Binding{platform::KeyCode::D, FlyCamera::Held::Right},
    Binding{platform::KeyCode::Q, FlyCamera::Held::Down},
    Binding{platform::KeyCode::E, FlyCamera::Held::Up},
    Binding{platform::KeyCode::LeftShift, FlyCamera::Held::Fast},
    Binding{platform::KeyCode::RightShift, FlyCamera::Held::Fast},
};

[[nodiscard]] bool sameCamera(const runtime::Camera& a, const runtime::Camera& b) {
    return a.position == b.position && a.rotation == b.rotation && a.verticalFov == b.verticalFov &&
           a.orthographicHeight == b.orthographicHeight && a.ev100 == b.ev100;
}

} // namespace

void FlyCamera::handle(const platform::WindowEvent& event) {
    if (const auto* key = std::get_if<platform::KeyEvent>(&event.payload)) {
        if (key->key == platform::KeyCode::R) {
            resetRequested_ = resetRequested_ || key->pressed;
            return;
        }
        for (const Binding& binding : kBindings) {
            if (binding.key == key->key) {
                held(binding.held) = key->pressed;
            }
        }
        return;
    }
    if (const auto* button = std::get_if<platform::MouseButtonEvent>(&event.payload)) {
        if (button->button == platform::MouseButton::Right) {
            held(Held::Look) = button->pressed;
        }
        return;
    }
    if (const auto* move = std::get_if<platform::MouseMoveEvent>(&event.payload)) {
        if (held(Held::Look) && pointer_) {
            lookDelta_[0] += move->x - (*pointer_)[0];
            lookDelta_[1] += move->y - (*pointer_)[1];
        }
        pointer_ = std::array{move->x, move->y};
        return;
    }
    if (const auto* scroll = std::get_if<platform::ScrollEvent>(&event.payload)) {
        evDelta_ -= scroll->dy * kEvPerNotch; // Wheel away from the user brightens.
        return;
    }
    if (const auto* focus = std::get_if<platform::FocusEvent>(&event.payload);
        focus != nullptr && !focus->focused) {
        held_ = {}; // Releases arrive at the other window.
    }
}

void FlyCamera::resetTo(const runtime::Camera& scene) {
    synced_ = scene;
    view_ = renderer::CameraDesc{.position = scene.position,
                                 .rotation = scene.rotation,
                                 .verticalFov = scene.verticalFov,
                                 .orthographicHeight = scene.orthographicHeight,
                                 .ev100 = scene.ev100};
    const Vec3 forward = rotate(scene.rotation, Vec3{0.0F, 0.0F, -1.0F});
    yaw_ = std::atan2(-static_cast<double>(forward.x), -static_cast<double>(forward.z));
    pitch_ = std::asin(std::clamp(static_cast<double>(forward.y), -1.0, 1.0));
}

bool FlyCamera::update(const runtime::Camera& scene, std::uint64_t nowNs) {
    bool changed = false;
    if (!synced_ || !sameCamera(*synced_, scene) || resetRequested_) {
        resetTo(scene);
        previous_.reset(); // A cut: no motion vectors across it.
        resetRequested_ = false;
        changed = true;
    }
    const double seconds =
        lastNs_ == 0 ? 0.0 : std::min(static_cast<double>(nowNs - lastNs_) * 1e-9, kMaxStepSeconds);
    lastNs_ = nowNs;
    changed = changed || lookDelta_ != std::array{0.0, 0.0} || evDelta_ != 0.0;

    yaw_ -= lookDelta_[0] * kLookRadiansPerPixel;
    pitch_ = std::clamp(pitch_ - (lookDelta_[1] * kLookRadiansPerPixel), -kPitchLimit, kPitchLimit);
    lookDelta_ = {0.0, 0.0};
    view_.ev100 += static_cast<float>(evDelta_);
    evDelta_ = 0.0;
    // The fly camera moves and turns the view; the lens and shutter follow the scene.
    changed = changed || view_.focalLength != scene.focalLength || view_.fNumber != scene.fNumber ||
              view_.focusDistance != scene.focusDistance ||
              view_.shutterAngle != scene.shutterAngle || view_.bladeCount != scene.bladeCount ||
              view_.tiltShift != std::array{scene.tiltShift.x, scene.tiltShift.y};
    view_.focalLength = scene.focalLength;
    view_.fNumber = scene.fNumber;
    view_.focusDistance = scene.focusDistance;
    view_.shutterAngle = scene.shutterAngle;
    view_.bladeCount = scene.bladeCount;
    view_.tiltShift = {scene.tiltShift.x, scene.tiltShift.y};
    view_.rotation =
        normalize(quatFromAxisAngle(Vec3{0.0F, 1.0F, 0.0F}, static_cast<float>(yaw_)) *
                  quatFromAxisAngle(Vec3{1.0F, 0.0F, 0.0F}, static_cast<float>(pitch_)));

    const Vec3 forward = rotate(view_.rotation, Vec3{0.0F, 0.0F, -1.0F});
    const Vec3 right = rotate(view_.rotation, Vec3{1.0F, 0.0F, 0.0F});
    if (const auto framed = std::exchange(framed_, std::nullopt)) {
        constexpr double kRoom = 1.3; // Around the sphere.
        const auto& [center, radius] = *framed;
        const double size = std::max(radius, 0.1) * kRoom;
        const double away =
            size / std::sin(static_cast<double>(std::min(view_.verticalFov, 2.0F)) * 0.5);
        view_.position = {center.x - (forward.x * away), center.y - (forward.y * away),
                          center.z - (forward.z * away)};
        if (view_.orthographicHeight > 0.0F) {
            view_.orthographicHeight = static_cast<float>(size * 2.0);
        }
        previous_.reset(); // A cut.
        changed = true;
    }
    const auto axis = [this](Held positive, Held negative) {
        return (held(positive) ? 1.0 : 0.0) - (held(negative) ? 1.0 : 0.0);
    };
    const double along = axis(Held::Forward, Held::Back);
    const double side = axis(Held::Right, Held::Left);
    const double vertical = axis(Held::Up, Held::Down);
    const double distance = kWalkSpeed * (held(Held::Fast) ? kFastFactor : 1.0) * seconds;
    view_.position.x += distance * ((along * forward.x) + (side * right.x));
    view_.position.y += distance * ((along * forward.y) + (side * right.y) + vertical);
    view_.position.z += distance * ((along * forward.z) + (side * right.z));
    return changed || along != 0.0 || side != 0.0 || vertical != 0.0;
}

void FlyCamera::apply(renderer::FrameDesc& frame) {
    frame.camera = view_;
    frame.previousCamera = previous_.value_or(view_);
    previous_ = view_;
}

} // namespace kagami::app
