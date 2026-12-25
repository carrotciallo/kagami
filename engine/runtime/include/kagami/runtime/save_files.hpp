// SPDX-License-Identifier: Apache-2.0
#pragma once

// Saved games on disk (docs/shipping.md §4): a SavedState with what a menu shows, one JSON file per
// slot and the one before it.

#include <kagami/core/error.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// For the list of saved games. The game has these from its own clocks, not from the world.
struct SaveAbout {
    std::string level;         ///< As the player knows it.
    std::uint64_t seconds = 0; ///< Played.
    std::string savedAt;       ///< ISO 8601, UTC.
    friend bool operator==(const SaveAbout&, const SaveAbout&) = default;
};

struct SaveFile {
    SaveAbout about;
    SavedState state;
};

/// `game` is the id of the program (platform::userDirectories()).
[[nodiscard]] std::string saveJson(std::string_view game, const SaveFile& save);
/// Migrates an older schema. ErrorCode::Unsupported for a file of a newer version or of another
/// game, which is not damaged; ErrorCode::InvalidArgument for one that is.
[[nodiscard]] Result<SaveFile> parseSave(std::string_view game, std::string_view text);

/// What a slot has: `save`, or why it cannot be used.
struct SaveSlot {
    std::string name;
    std::optional<SaveFile> save;
    bool previous = false; ///< The last one is damaged or missing: this is the one before.
    std::string problem;   ///< Of the last one.
};

class SaveSlots {
public:
    /// The first write() makes `directory`.
    SaveSlots(std::filesystem::path directory, std::string game);

    /// A slot is [a-z0-9_-]{1,32} and no name of a Windows device. The saved game before stays as
    /// the previous one unless it is damaged, and at every moment one of the two is good.
    [[nodiscard]] Result<void> write(std::string_view slot, const SaveFile& save) const;
    /// Fails for a name that is no slot and for one that has no file.
    [[nodiscard]] Result<SaveSlot> read(std::string_view slot) const;
    /// Every slot with a file, by name.
    [[nodiscard]] std::vector<SaveSlot> list() const;

private:
    [[nodiscard]] std::filesystem::path pathOf(std::string_view slot) const;
    [[nodiscard]] std::filesystem::path previousPathOf(std::string_view slot) const;

    std::filesystem::path directory_;
    std::string game_;
};

} // namespace kagami::runtime
