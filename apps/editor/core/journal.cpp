// SPDX-License-Identifier: Apache-2.0
#include "journal.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/core/json.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/system.hpp>

#include <chrono>
#include <cstddef>
#include <format>
#include <fstream>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace kagami::editor {
namespace {

constexpr std::string_view kEditorAppId = "dev.kagami.editor";

[[nodiscard]] std::uint64_t unixSecondsNow() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now).count();
    return seconds > 0 ? static_cast<std::uint64_t>(seconds) : 0U;
}

[[nodiscard]] std::uint64_t hashText(std::string_view text) noexcept {
    return hash64(std::as_bytes(std::span(text)));
}

[[nodiscard]] std::optional<JournalEntry> parseLine(std::string_view line) {
    if (line.empty()) {
        return std::nullopt;
    }
    auto doc = json::read(line);
    if (!doc) {
        return std::nullopt;
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    if (!yyjson_is_obj(root)) {
        return std::nullopt;
    }
    const yyjson_val* tsVal = yyjson_obj_get(root, "timestamp");
    const yyjson_val* authorVal = yyjson_obj_get(root, "author");
    const yyjson_val* nameVal = yyjson_obj_get(root, "name");
    const yyjson_val* textVal = yyjson_obj_get(root, "sceneText");
    const yyjson_val* hashVal = yyjson_obj_get(root, "hash");
    if (!yyjson_is_uint(tsVal) || !yyjson_is_str(authorVal) || !yyjson_is_str(nameVal) ||
        !yyjson_is_str(textVal) || !yyjson_is_uint(hashVal)) {
        return std::nullopt;
    }
    const std::string_view sceneText(yyjson_get_str(textVal), yyjson_get_len(textVal));
    if (yyjson_get_uint(hashVal) != hashText(sceneText)) {
        return std::nullopt;
    }
    return JournalEntry{
        .timestamp = yyjson_get_uint(tsVal),
        .author = std::string(yyjson_get_str(authorVal), yyjson_get_len(authorVal)),
        .name = std::string(yyjson_get_str(nameVal), yyjson_get_len(nameVal)),
        .sceneText = std::string(sceneText),
    };
}

[[nodiscard]] Result<std::string> serializeEntry(const JournalEntry& entry) {
    const json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    if (!doc) {
        return makeError(ErrorCode::OutOfMemory, "cannot allocate journal JSON document");
    }
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_doc_set_root(doc.get(), root);
    yyjson_mut_obj_add_uint(doc.get(), root, "timestamp", entry.timestamp);
    yyjson_mut_obj_add_strncpy(doc.get(), root, "author", entry.author.data(), entry.author.size());
    yyjson_mut_obj_add_strncpy(doc.get(), root, "name", entry.name.data(), entry.name.size());
    yyjson_mut_obj_add_strncpy(doc.get(), root, "sceneText", entry.sceneText.data(),
                               entry.sceneText.size());
    yyjson_mut_obj_add_uint(doc.get(), root, "hash", hashText(entry.sceneText));
    std::string line = json::write(doc.get(), YYJSON_WRITE_NOFLAG);
    if (line.empty()) {
        return makeError(ErrorCode::OutOfMemory, "cannot serialize journal entry");
    }
    line += '\n';
    return line;
}

constexpr std::uintmax_t kMostBytes = std::uintmax_t{16} << 20U;

/// Whether an entry can go behind what the file holds. A crash leaves a line without its end,
/// which would swallow the entry.
[[nodiscard]] bool takesEntries(const std::filesystem::path& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size == 0) {
        return true;
    }
    if (size > kMostBytes) {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    in.seekg(-1, std::ios::end);
    return in.get() == '\n';
}

[[nodiscard]] std::string sceneKey(const std::filesystem::path& scenePath) {
    std::error_code ec;
    std::filesystem::path normalized = std::filesystem::weakly_canonical(scenePath, ec);
    if (ec || normalized.empty()) {
        normalized = scenePath.lexically_normal();
    }
    return toHex(hash128(normalized.generic_string()));
}

} // namespace

Result<EditJournal> EditJournal::open(const std::filesystem::path& scenePath,
                                      const std::filesystem::path& stateRoot) {
    if (scenePath.empty()) {
        return makeError(ErrorCode::InvalidArgument, "scene path must not be empty");
    }
    auto dirs = platform::userDirectories(kEditorAppId, stateRoot);
    if (!dirs) {
        return std::unexpected(dirs.error());
    }
    const std::filesystem::path journalDir = dirs->data / "journals";
    std::error_code ec;
    std::filesystem::create_directories(journalDir, ec);
    if (ec) {
        return makeError(ErrorCode::Io, std::format("cannot create journal directory {}: {}",
                                                    journalDir.string(), ec.message()));
    }
    return EditJournal(journalDir / (sceneKey(scenePath) + ".jsonl"));
}

Result<void> EditJournal::append(std::string_view name, std::string_view author,
                                 std::string_view sceneText) {
    const JournalEntry entry{.timestamp = unixSecondsNow(),
                             .author = std::string(author),
                             .name = std::string(name),
                             .sceneText = std::string(sceneText)};
    auto line = serializeEntry(entry);
    if (!line) {
        return std::unexpected(line.error());
    }
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    if (ec) {
        return makeError(ErrorCode::Io, std::format("cannot create journal directory {}: {}",
                                                    path_.parent_path().string(), ec.message()));
    }
    // Only the last entry matters, so a file that has grown or was cut off starts anew with it.
    if (!takesEntries(path_)) {
        return platform::writeFileAtomic(path_, std::as_bytes(std::span(*line)));
    }
    std::ofstream out(path_, std::ios::binary | std::ios::app);
    if (!out) {
        return makeError(ErrorCode::Io, std::format("cannot open journal {}", path_.string()));
    }
    out.write(line->data(), static_cast<std::streamsize>(line->size()));
    out.flush();
    if (!out) {
        return makeError(ErrorCode::Io, std::format("cannot write journal {}", path_.string()));
    }
    return {};
}

Result<JournalEntry> EditJournal::recoverLatest() const {
    std::error_code ec;
    if (!std::filesystem::exists(path_, ec) || ec) {
        return makeError(ErrorCode::NotFound, "no recovery journal exists");
    }
    auto bytes = platform::readFile(path_);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    const std::string_view content(
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): reading UTF-8 JSONL bytes
        reinterpret_cast<const char*>(bytes->data()), bytes->size());
    std::optional<JournalEntry> latest;
    std::size_t pos = 0;
    while (pos < content.size()) {
        const std::size_t next = content.find('\n', pos);
        const std::size_t end = next == std::string_view::npos ? content.size() : next;
        std::string_view line = content.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (auto parsed = parseLine(line); parsed) {
            latest = std::move(*parsed);
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    if (!latest) {
        return makeError(ErrorCode::NotFound, "no complete entry in recovery journal");
    }
    return std::move(*latest);
}

Result<void> EditJournal::clear() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    if (ec) {
        return makeError(ErrorCode::Io,
                         std::format("cannot remove journal {}: {}", path_.string(), ec.message()));
    }
    return {};
}

} // namespace kagami::editor
