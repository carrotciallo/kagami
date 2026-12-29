// SPDX-License-Identifier: Apache-2.0
#pragma once

// Crash recovery journal (RFC 0006 §3.3): newline-delimited JSONL entries stored in the user's
// data directory, keyed by a content hash of the scene path, never inside the source tree.

#include <kagami/core/error.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace kagami::editor {

struct JournalEntry {
    std::uint64_t timestamp = 0; ///< Seconds since Unix epoch.
    std::string author;
    std::string name;
    std::string sceneText;
};

class EditJournal {
public:
    /// Opens (or prepares) the recovery journal for `scenePath`. When `stateRoot` is non-empty,
    /// files live beneath it instead of the OS user data directory (for tests).
    [[nodiscard]] static Result<EditJournal> open(const std::filesystem::path& scenePath,
                                                  const std::filesystem::path& stateRoot = {});

    /// Appends one complete entry and flushes it to disk.
    [[nodiscard]] Result<void> append(std::string_view name, std::string_view author,
                                      std::string_view sceneText);

    /// The last intact entry. The end of the file may be cut off or damaged after a crash.
    [[nodiscard]] Result<JournalEntry> recoverLatest() const;

    /// Removes the journal file (called on Save or Discard).
    [[nodiscard]] Result<void> clear();

    /// The path of the JSONL file on disk (outside the source tree).
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    explicit EditJournal(std::filesystem::path path) : path_(std::move(path)) {}

    std::filesystem::path path_;
};

} // namespace kagami::editor
