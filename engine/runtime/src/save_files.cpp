// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/save_files.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <system_error>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr std::uint64_t kVersion = 1;
constexpr std::uintmax_t kMaxBytes = 16U << 20U;
constexpr std::string_view kExtension = ".json";
constexpr std::string_view kPrevious = ".previous";

std::unexpected<Error> damaged(std::string_view what) {
    return makeError(ErrorCode::InvalidArgument,
                     std::format("the saved game is damaged: {}", what));
}

std::string_view stringOf(yyjson_val const* value) {
    return yyjson_is_str(value) ? std::string_view(yyjson_get_str(value), yyjson_get_len(value))
                                : std::string_view{};
}

/// The entities as a scene, whose reader and migrations then serve saved games as well.
Registry sceneOf(const SavedState& state) {
    Registry scene;
    for (const SavedEntity& saved : state.entities) {
        const Entity entity = scene.create();
        scene.set(entity, Persistent{.key = saved.key});
        if (saved.transform) {
            scene.set(entity, *saved.transform);
        }
        if (saved.state) {
            scene.set(entity, *saved.state);
        }
    }
    return scene;
}

std::vector<SavedEntity> entitiesOf(const Registry& scene) {
    std::vector<SavedEntity> out;
    scene.each<const Persistent>([&](Entity entity, const Persistent& persistent) {
        const auto* transform = scene.get<Transform>(entity);
        const auto* state = scene.get<ScriptState>(entity);
        out.push_back({.key = persistent.key,
                       .transform = transform != nullptr ? std::optional(*transform) : std::nullopt,
                       .state = state != nullptr ? std::optional(*state) : std::nullopt});
    });
    std::ranges::sort(out, {}, &SavedEntity::key);
    return out;
}

Result<std::vector<std::uint32_t>> removedOf(yyjson_val const* list) {
    if (!yyjson_is_arr(list)) {
        return damaged("no list \"removed\"");
    }
    std::vector<std::uint32_t> out;
    for (std::size_t i = 0; i < yyjson_arr_size(list); ++i) {
        yyjson_val const* key = yyjson_arr_get(list, i);
        if (!yyjson_is_uint(key) ||
            yyjson_get_uint(key) > std::numeric_limits<std::uint32_t>::max()) {
            return damaged("a key that is none");
        }
        out.push_back(static_cast<std::uint32_t>(yyjson_get_uint(key)));
    }
    return out;
}

Result<Registry> readScene(yyjson_val const* scene) {
    yyjson_val const* version = yyjson_obj_get(scene, "schema_version");
    if (yyjson_is_uint(version) && yyjson_get_uint(version) > kSchemaVersion) {
        return makeError(ErrorCode::Unsupported, "the saved game is of a newer version");
    }
    std::size_t length = 0;
    const std::unique_ptr<char, decltype(&std::free)> text(
        yyjson_val_write(scene, YYJSON_WRITE_NOFLAG, &length), &std::free);
    if (!text) {
        return damaged("no \"scene\"");
    }
    auto registry = parseSceneJson({text.get(), length});
    return registry ? std::move(registry) : damaged(registry.error().message);
}

bool validSlot(std::string_view slot) {
    const auto plain = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    };
    // Windows opens a device for these names, with any extension.
    constexpr std::array<std::string_view, 4> kDevices{"con", "prn", "aux", "nul"};
    const bool port = slot.size() == 4 && (slot.starts_with("com") || slot.starts_with("lpt")) &&
                      slot.back() >= '0' && slot.back() <= '9';
    return !slot.empty() && slot.size() <= 32 && std::ranges::all_of(slot, plain) &&
           !std::ranges::contains(kDevices, slot) && !port;
}

Result<std::vector<std::byte>> readBytes(const std::filesystem::path& path) {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (!error && size > kMaxBytes) {
        return damaged("it is too large");
    }
    return platform::readFile(path);
}

Result<SaveFile> parseBytes(std::string_view game, std::span<const std::byte> bytes) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as text
    return parseSave(game, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

} // namespace

std::string saveJson(std::string_view game, const SaveFile& save) {
    const auto scene = json::read(writeSceneJson(sceneOf(save.state)));
    KAGAMI_ASSERT(scene.has_value(), "a written scene is valid JSON");
    const json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_obj_add_uint(d, root, "save_version", kVersion);
    yyjson_mut_obj_add_strncpy(d, root, "game", game.data(), game.size());
    yyjson_mut_val* about = yyjson_mut_obj_add_obj(d, root, "about");
    yyjson_mut_obj_add_strncpy(d, about, "level", save.about.level.data(), save.about.level.size());
    yyjson_mut_obj_add_uint(d, about, "seconds", save.about.seconds);
    yyjson_mut_obj_add_strncpy(d, about, "saved_at", save.about.savedAt.data(),
                               save.about.savedAt.size());
    const std::string level = toString(save.state.level);
    yyjson_mut_obj_add_strncpy(d, root, "level", level.data(), level.size());
    yyjson_mut_val* removed = yyjson_mut_obj_add_arr(d, root, "removed");
    for (const std::uint32_t key : save.state.removed) {
        yyjson_mut_arr_add_uint(d, removed, key);
    }
    yyjson_mut_obj_add_val(d, root, "scene",
                           yyjson_val_mut_copy(d, yyjson_doc_get_root(scene->get())));
    return json::write(d, YYJSON_WRITE_PRETTY_TWO_SPACES | YYJSON_WRITE_NEWLINE_AT_END);
}

Result<SaveFile> parseSave(std::string_view game, std::string_view text) {
    const auto doc = json::read(text);
    if (!doc) {
        return damaged(doc.error().message);
    }
    yyjson_val const* root = yyjson_doc_get_root(doc->get());
    yyjson_val const* version = yyjson_obj_get(root, "save_version");
    if (!yyjson_is_uint(version) || yyjson_get_uint(version) == 0) {
        return damaged("no version");
    }
    if (yyjson_get_uint(version) > kVersion) {
        return makeError(ErrorCode::Unsupported, "the saved game is of a newer version");
    }
    if (const auto of = stringOf(yyjson_obj_get(root, "game")); of != game) {
        return makeError(ErrorCode::Unsupported, std::format("the saved game is one of '{}'", of));
    }
    const auto level = parseGuid(stringOf(yyjson_obj_get(root, "level")));
    if (!level || level->isNull()) {
        return damaged("no level");
    }
    auto removed = removedOf(yyjson_obj_get(root, "removed"));
    if (!removed) {
        return std::unexpected(std::move(removed.error()));
    }
    const auto scene = readScene(yyjson_obj_get(root, "scene"));
    if (!scene) {
        return std::unexpected(scene.error());
    }
    yyjson_val const* about = yyjson_obj_get(root, "about");
    return SaveFile{
        .about = {.level = std::string(stringOf(yyjson_obj_get(about, "level"))),
                  .seconds = yyjson_get_uint(yyjson_obj_get(about, "seconds")),
                  .savedAt = std::string(stringOf(yyjson_obj_get(about, "saved_at")))},
        .state = {.level = *level, .entities = entitiesOf(*scene), .removed = std::move(*removed)}};
}

// --- Slots -------------------------------------------------------------------------------------

SaveSlots::SaveSlots(std::filesystem::path directory, std::string game)
    : directory_(std::move(directory)), game_(std::move(game)) {}

std::filesystem::path SaveSlots::pathOf(std::string_view slot) const {
    return directory_ / std::format("{}{}", slot, kExtension);
}

std::filesystem::path SaveSlots::previousPathOf(std::string_view slot) const {
    return directory_ / std::format("{}{}{}", slot, kPrevious, kExtension);
}

Result<void> SaveSlots::write(std::string_view slot, const SaveFile& save) const {
    if (!validSlot(slot)) {
        return makeError(ErrorCode::InvalidArgument, std::format("'{}' is no slot", slot));
    }
    std::error_code error;
    std::filesystem::create_directories(directory_, error);
    if (error) {
        return makeError(ErrorCode::Io, std::format("cannot create the directory {}: {}",
                                                    directory_.string(), error.message()));
    }
    if (const auto present = readBytes(pathOf(slot))) {
        const auto parsed = parseBytes(game_, *present);
        if (parsed || parsed.error().code == ErrorCode::Unsupported) {
            if (auto kept = platform::writeFileAtomic(previousPathOf(slot), *present,
                                                      platform::Durability::Disk);
                !kept) {
                return kept;
            }
        }
    }
    const std::string text = saveJson(game_, save);
    return platform::writeFileAtomic(pathOf(slot), std::as_bytes(std::span(text)),
                                     platform::Durability::Disk);
}

Result<SaveSlot> SaveSlots::read(std::string_view slot) const {
    if (!validSlot(slot)) {
        return makeError(ErrorCode::InvalidArgument, std::format("'{}' is no slot", slot));
    }
    const auto load = [this](const std::filesystem::path& path) {
        return readBytes(path).and_then(
            [this](const std::vector<std::byte>& bytes) { return parseBytes(game_, bytes); });
    };
    SaveSlot out{.name = std::string(slot), .save = {}, .previous = false, .problem = {}};
    auto last = load(pathOf(slot));
    if (last) {
        out.save = std::move(*last);
        return out;
    }
    out.problem = last.error().message;
    if (last.error().code == ErrorCode::Unsupported) {
        return out;
    }
    auto before = load(previousPathOf(slot));
    if (before) {
        out.save = std::move(*before);
        out.previous = true;
    } else if (last.error().code == ErrorCode::NotFound &&
               before.error().code == ErrorCode::NotFound) {
        return std::unexpected(std::move(last.error()));
    }
    return out;
}

std::vector<SaveSlot> SaveSlots::list() const {
    std::set<std::string> names;
    std::error_code error;
    for (std::filesystem::directory_iterator it(directory_, error), end; !error && it != end;
         it.increment(error)) {
        if (it->path().extension() != kExtension) {
            continue;
        }
        const std::filesystem::path stem = it->path().stem();
        names.insert((stem.extension() == kPrevious ? stem.stem() : stem).string());
    }
    std::vector<SaveSlot> out;
    for (const std::string& name : names) {
        if (auto slot = read(name)) { // Any other file of the directory is none.
            out.push_back(std::move(*slot));
        }
    }
    return out;
}

} // namespace kagami::runtime
