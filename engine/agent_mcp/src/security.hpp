// SPDX-License-Identifier: Apache-2.0
#pragma once

// Input hardening for tool arguments (Charter §21.3, docs/mcp.md §4). File writes are confined to
// the project root and /tmp/kagami-*. Argument text itself is not scanned for shell syntax: no
// tool passes text to a shell, and rejecting characters a scene legitimately contains only
// narrowed what agents could express (docs/mcp.md §4).

#include "json.hpp"

#include <kagami/core/error.hpp>

#include <filesystem>
#include <string_view>

namespace kagami::agent_mcp {

/// The file an AssetWrite tool may write for `path`: relative to `projectRoot` (when set) or
/// absolute under /tmp/kagami-*, made of [A-Za-z0-9._/-], without "..", ending in ".json", in
/// an existing directory, and still inside its root after resolving symbolic links.
[[nodiscard]] Result<std::filesystem::path>
resolveWritePath(std::string_view path, const std::filesystem::path& projectRoot);

/// Validates an asset destination path relative to `projectRoot`: made of [A-Za-z0-9._/-],
/// relative (no leading '/' or ".."), ending in a supported cooker asset extension (.glb, .vrm,
/// .png, .jpg, .hdr, .wav, .ies, .luau, .json), and staying inside `projectRoot` after resolving
/// symbolic links on existing ancestor directories. Returns the normalized relative path.
[[nodiscard]] Result<std::string> resolveAssetPath(std::string_view relativePath,
                                                   const std::filesystem::path& projectRoot);

} // namespace kagami::agent_mcp
