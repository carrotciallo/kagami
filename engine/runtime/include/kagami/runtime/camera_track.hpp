// SPDX-License-Identifier: Apache-2.0
#pragma once

// A camera's path through the shots of a film (docs/prototype.md, Deterministic camera sequence):
// the content of a .ktrack and of its source, a `*.track.json`.

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/components.hpp>

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// One camera for each rendered frame, at a fixed rate.
struct CameraTrack {
    /// What a shot leaves out is up to whoever plays it.
    struct Post {
        std::optional<float> bloom;
        std::optional<float> flare;
        std::optional<float> glare;
        std::optional<float> vignette;
        std::optional<renderer::DrtLook> look;
    };
    struct Sun {
        Quat rotation;
        Light light;
    };
    struct Shot {
        Post post;
        std::optional<Sun> sun;     ///< Replaces the scene's.
        std::vector<Camera> frames; ///< At least one.
    };

    double fps = 24.0;
    std::vector<Shot> shots; ///< At least one.
};

/// The errors name the member.
[[nodiscard]] Result<CameraTrack> parseCameraTrack(std::string_view json);
[[nodiscard]] std::vector<std::byte> writeCameraTrack(const CameraTrack& track);
[[nodiscard]] Result<CameraTrack> readCameraTrack(std::span<const std::byte> bytes);

} // namespace kagami::runtime
