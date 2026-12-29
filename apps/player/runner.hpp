// SPDX-License-Identifier: Apache-2.0
#pragma once

// Windowed standalone runtime loop shared by kagami_player development and shipping entry points.

#include "package.hpp"

#include <kagami/core/error.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/settings.hpp>

#include <filesystem>
#include <optional>
#include <string>

namespace kagami::player {

struct RunOptions {
    exporter::GameDescription game;
    std::filesystem::path assets;
    std::string shaders;
    std::filesystem::path hrtf; ///< Empty skips spatial audio output.
    std::optional<platform::UserDirectories> user;
    std::string input; ///< Optional recorded input track JSON file.
    bool windowed = false;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    runtime::Settings settings;
};

/// Settings file path inside the user's config directory.
[[nodiscard]] std::filesystem::path settingsFile(const platform::UserDirectories& user);

/// Opens window, GPU device, renderer, assets, audio and PlaySession, and runs until exit.
[[nodiscard]] Result<void> runWindowed(const RunOptions& options);

} // namespace kagami::player
