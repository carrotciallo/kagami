// SPDX-License-Identifier: Apache-2.0
#pragma once

// Input hardening for tool arguments (Charter §21.3, docs/mcp.md §4). Nothing a tool receives
// reaches a shell, but text that looks like one is rejected outright, and file writes are
// confined to the project root and /tmp/kagami-*.

#include "json.hpp"

#include <kagami/core/error.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace kagami::agent_mcp {

/// Why the first string in `value` (keys included, at any depth) is unacceptable: it holds a
/// control character or a shell metacharacter (` $ ; | & < > \). Nothing when all are clean.
/// `program`, when given, is a string value exempt from the check: program text that only ever
/// reaches the sandboxed Luau compiler.
[[nodiscard]] std::optional<std::string> rejectShellLike(yyjson_val* value,
                                                         yyjson_val const* program = nullptr);

/// The file an AssetWrite tool may write for `path`: relative to `projectRoot` (when set) or
/// absolute under /tmp/kagami-*, made of [A-Za-z0-9._/-], without "..", ending in ".json", in
/// an existing directory, and still inside its root after resolving symbolic links.
[[nodiscard]] Result<std::filesystem::path>
resolveWritePath(std::string_view path, const std::filesystem::path& projectRoot);

} // namespace kagami::agent_mcp
