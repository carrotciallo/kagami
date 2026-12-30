// SPDX-License-Identifier: Apache-2.0
#include "package.hpp"

#include "cooker.hpp"
#include "credits.hpp"
#include "json_members.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/nav_tiles.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <iterator>
#include <map>
#include <optional>
#include <system_error>
#include <utility>

namespace kagami::exporter {
namespace {

using runtime::cooked::ManifestEntry;

/// Part of a path on every system.
[[nodiscard]] bool plainName(std::string_view name) {
    const auto plain = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    };
    return !name.empty() && name.front() != '.' && std::ranges::all_of(name, plain);
}

[[nodiscard]] Result<const ManifestEntry*> rootNamed(const runtime::Manifest& manifest,
                                                     std::string_view name) {
    const auto named = [&](const ManifestEntry& entry) {
        return runtime::Manifest::nameOf(entry) == name;
    };
    const auto count = std::ranges::count_if(manifest.entries, named);
    if (count != 1) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("root '{}': {} assets have this name", name, count));
    }
    return manifest.findByName(name);
}

[[nodiscard]] std::span<const std::byte> bytesOf(std::string_view text) {
    return std::as_bytes(std::span(text));
}

[[nodiscard]] Result<void> makeDirectory(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::create_directories(path, error);
    return error ? makeError(ErrorCode::Io,
                             std::format("cannot create {}: {}", path.string(), error.message()))
                 : Result<void>{};
}

[[nodiscard]] Result<void> copyFile(const std::filesystem::path& from,
                                    const std::filesystem::path& to) {
    return platform::readFile(from).and_then(
        [&](const std::vector<std::byte>& bytes) { return platform::writeFileAtomic(to, bytes); });
}

[[nodiscard]] Result<void> writeAssets(const PackageInputs& inputs,
                                       const runtime::Manifest& manifest,
                                       const std::filesystem::path& to) {
    if (auto made = makeDirectory(to / "data"); !made) {
        return made;
    }
    for (const ManifestEntry& entry : manifest.entries) {
        auto copied =
            runtime::readArtifact(inputs.assets, entry, entry.type)
                .and_then([&](const std::vector<std::byte>& bytes) {
                    return platform::writeFileAtomic(to / runtime::Manifest::pathOf(entry), bytes);
                });
        if (!copied) {
            return copied;
        }
    }
    // Not in the manifest: the walkable ground of all scenes (docs/gameplay.md §9).
    std::error_code error;
    if (std::filesystem::exists(inputs.assets / runtime::kNavTilesFile, error)) {
        if (auto copied =
                copyFile(inputs.assets / runtime::kNavTilesFile, to / runtime::kNavTilesFile);
            !copied) {
            return copied;
        }
    }
    return platform::writeFileAtomic(to / "manifest.bin", runtime::writeManifest(manifest));
}

[[nodiscard]] Result<std::string> creditsFor(const PackageInputs& inputs,
                                             const runtime::Manifest& manifest) {
    const auto sources = cooker::sourceFiles(inputs.assets);
    if (!sources) {
        return std::unexpected(sources.error());
    }
    std::vector<std::filesystem::path> files{inputs.hrtf};
    for (const ManifestEntry& entry : manifest.entries) {
        const auto source = sources->find(entry.guid);
        if (source == sources->end()) {
            return makeError(ErrorCode::NotFound,
                             std::format("cookdb.bin does not know the asset '{}'",
                                         runtime::Manifest::nameOf(entry)));
        }
        files.push_back(source->second);
    }
    return creditsOf(files, inputs.assetLicenses, inputs.ownAssets);
}

[[nodiscard]] Result<void> writeShaders(const std::filesystem::path& from,
                                        const std::filesystem::path& to) {
    if (auto made = makeDirectory(to); !made) {
        return made;
    }
    std::error_code error;
    std::size_t copied = 0;
    for (std::filesystem::directory_iterator file(from, error), end; !error && file != end;
         file.increment(error)) {
        if (file->path().extension() != ".spv") {
            continue;
        }
        if (auto result = copyFile(file->path(), to / file->path().filename()); !result) {
            return result;
        }
        ++copied;
    }
    if (error || copied == 0) {
        return makeError(ErrorCode::NotFound, "no shaders in " + from.string());
    }
    return {};
}

/// Copies the files below `from`, which must not replace one of the package.
[[nodiscard]] Result<void> writeVendor(const std::filesystem::path& from,
                                       const std::filesystem::path& to) {
    if (from.empty()) {
        return {};
    }
    std::error_code error;
    std::filesystem::copy(from, to, std::filesystem::copy_options::recursive, error);
    return error ? makeError(ErrorCode::Io, std::format("cannot copy the vendor files of {}: {}",
                                                        from.string(), error.message()))
                 : Result<void>{};
}

[[nodiscard]] Result<void> writeProgram(const PackageInputs& inputs,
                                        const std::filesystem::path& to) {
    return copyFile(inputs.program, to).and_then([&] -> Result<void> {
        using std::filesystem::perms;
        std::error_code error;
        std::filesystem::permissions(to,
                                     perms::owner_all | perms::group_read | perms::group_exec |
                                         perms::others_read | perms::others_exec,
                                     error);
        return error ? makeError(ErrorCode::Io, "cannot make the program executable")
                     : Result<void>{};
    });
}

[[nodiscard]] std::string readme(const PackageInputs& inputs, std::span<const std::byte> program) {
    const GameDescription& game = inputs.game;
    std::string text = std::format("{} {}\n\n", game.title, game.version);
    text += "It needs a graphics card with hardware ray tracing and mesh shaders, 8 GB of video\n"
            "memory, and a driver for Vulkan 1.4.\n";
    switch (inputs.platform) {
    case Platform::Linux:
        text +=
            std::format("It runs on Wayland, on systems with glibc {} and libstdc++ (GLIBCXX) {} "
                        "or newer. The\n"
                        "libraries that it needs from the system are wayland-client, xkbcommon and "
                        "udev. It uses\n"
                        "PipeWire or ALSA for sound, and libdecor for a window frame where the "
                        "desktop has none.\n\n"
                        "Start: ./{}\n\n"
                        "Your files:\n"
                        "    ~/.config/{}        settings\n"
                        "    ~/.local/share/{}   saved games\n"
                        "    ~/.cache/{}         compiled shaders and the log of the last run\n",
                        newestVersion(program, "GLIBC_"), newestVersion(program, "GLIBCXX_"),
                        game.program, game.id, game.id, game.id);
        break;
    case Platform::Windows:
        text += std::format("It runs on Windows 10 version 1903 or newer.\n\n"
                            "Start: {}.exe\n\n"
                            "Your files:\n"
                            "    %LOCALAPPDATA%\\{}\\config   settings\n"
                            "    %LOCALAPPDATA%\\{}\\data     saved games\n"
                            "    %LOCALAPPDATA%\\{}\\cache    compiled shaders and the log of the "
                            "last run\n",
                            game.program, game.id, game.id, game.id);
        break;
    }
    text +=
        "\nThe directory licenses has the licenses of the game, of the software in it and of its\n"
        "pictures, fonts, models and sounds.\n\n"
        "It is always safe to delete the compiled shaders. The next start then takes longer.\n\n"
        "If the game does not start, run it from a terminal. It says what is wrong, and the\n"
        "log has the details.\n";
    return text;
}

/// Copies a file that a package need not have.
[[nodiscard]] Result<void> copyGiven(const std::filesystem::path& from,
                                     const std::filesystem::path& to) {
    return from.empty() ? Result<void>{} : copyFile(from, to);
}

/// All that the description names, which kagami_player looks for.
[[nodiscard]] std::vector<std::string> rootsOf(const GameDescription& game) {
    std::vector<std::string> roots = game.roots;
    for (const std::string& name : {game.start, game.fonts, game.hud, game.menu}) {
        if (!name.empty()) {
            roots.push_back(name);
        }
    }
    return roots;
}

[[nodiscard]] Result<void> parseGameActions(const yyjson_val* root,
                                            std::vector<ActionSpec>& actions) {
    return cooker::eachOf(
        root, "actions", "game",
        [&](const yyjson_val* item, const std::string& path) -> Result<void> {
            if (!yyjson_is_obj(item)) {
                return cooker::invalid(path, "expected an object");
            }
            cooker::Members am(item, path, {"name", "kind", "bindings"});
            ActionSpec spec{.name = std::string(am.text("name")),
                            .kind = std::string(am.text("kind")),
                            .bindings = {}};
            if (auto valid = am.result(); !valid) {
                return valid;
            }
            if (spec.name.empty()) {
                return cooker::invalid(path, "needs a non-empty 'name'");
            }
            if (yyjson_obj_get(item, "kind") == nullptr) {
                spec.kind = "button";
            } else if (spec.kind != "button" && spec.kind != "axis" && spec.kind != "stick") {
                return cooker::invalid(path + ".kind", "expected 'button', 'axis', or 'stick'");
            }
            auto bindingsValid = cooker::eachOf(
                item, "bindings", path,
                [&](const yyjson_val* binding, const std::string& bpath) -> Result<void> {
                    if (!yyjson_is_str(binding) || yyjson_get_len(binding) == 0) {
                        return cooker::invalid(bpath, "expected a non-empty string");
                    }
                    spec.bindings.emplace_back(yyjson_get_str(binding), yyjson_get_len(binding));
                    return {};
                });
            if (!bindingsValid) {
                return bindingsValid;
            }
            actions.push_back(std::move(spec));
            return {};
        });
}

} // namespace

Result<GameDescription> parseGame(std::string_view json) {
    const auto doc = json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    cooker::Members m(root, "game",
                      {"id", "title", "program", "version", "roots", "start", "fonts", "hud",
                       "menu", "executable", "bloom", "vignette", "lighting_rows", "actions"});
    const float rows = std::clamp(m.number("lighting_rows", 0.0F), 0.0F, 4320.0F);
    GameDescription game{.id = std::string(m.text("id")),
                         .title = std::string(m.text("title")),
                         .program = std::string(m.text("program")),
                         .version = std::string(m.text("version")),
                         .roots = {},
                         .start = std::string(m.text("start")),
                         .fonts = std::string(m.text("fonts")),
                         .hud = std::string(m.text("hud")),
                         .menu = std::string(m.text("menu")),
                         .executable = std::string(m.text("executable")),
                         .bloom = m.number("bloom", 0.04F),
                         .vignette = m.number("vignette", 0.2F),
                         .lightingRows = static_cast<std::uint32_t>(rows),
                         .actions = {}};
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (!std::isfinite(game.bloom) || game.bloom < 0.0F) {
        return makeError(ErrorCode::InvalidArgument, "game.bloom: expected a finite number >= 0");
    }
    if (!std::isfinite(game.vignette) || game.vignette < 0.0F || game.vignette > 1.0F) {
        return makeError(ErrorCode::InvalidArgument,
                         "game.vignette: expected a finite number in [0, 1]");
    }
    const yyjson_val* roots = yyjson_obj_get(root, "roots");
    if (roots != nullptr && !yyjson_is_arr(roots)) {
        return makeError(ErrorCode::InvalidArgument, "game.roots: expected a list");
    }
    for (std::size_t i = 0; i < yyjson_arr_size(roots); ++i) {
        const yyjson_val* name = yyjson_arr_get(roots, i);
        if (!yyjson_is_str(name) || yyjson_get_len(name) == 0) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("game.roots[{}]: expected a non-empty string", i));
        }
        game.roots.emplace_back(yyjson_get_str(name), yyjson_get_len(name));
    }
    if (auto actionsValid = parseGameActions(root, game.actions); !actionsValid) {
        return std::unexpected(actionsValid.error());
    }
    if (game.id.empty() || game.title.empty() || !plainName(game.program) ||
        !plainName(game.version) || game.roots.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "game: needs an id, a title, a program and a version of [a-z0-9._-], and "
                         "the names of its root assets");
    }
    return game;
}

std::string writeGameJson(const GameDescription& game) {
    const json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_doc_set_root(doc.get(), root);
    const auto addStr = [&](yyjson_mut_val* obj, const char* key, std::string_view value) {
        yyjson_mut_obj_add(obj, yyjson_mut_str(doc.get(), key),
                           yyjson_mut_strncpy(doc.get(), value.data(), value.size()));
    };
    const auto addOptStr = [&](const char* key, std::string_view value) {
        if (!value.empty()) {
            addStr(root, key, value);
        }
    };
    addStr(root, "id", game.id);
    addStr(root, "title", game.title);
    addStr(root, "program", game.program);
    addStr(root, "version", game.version);
    yyjson_mut_val* roots = yyjson_mut_arr(doc.get());
    for (const std::string& name : game.roots) {
        yyjson_mut_arr_append(roots, yyjson_mut_strncpy(doc.get(), name.data(), name.size()));
    }
    yyjson_mut_obj_add(root, yyjson_mut_str(doc.get(), "roots"), roots);
    addOptStr("start", game.start);
    addOptStr("fonts", game.fonts);
    addOptStr("hud", game.hud);
    addOptStr("menu", game.menu);
    addOptStr("executable", game.executable);
    yyjson_mut_obj_add(root, yyjson_mut_str(doc.get(), "bloom"),
                       yyjson_mut_float(doc.get(), game.bloom));
    yyjson_mut_obj_add(root, yyjson_mut_str(doc.get(), "vignette"),
                       yyjson_mut_float(doc.get(), game.vignette));
    if (game.lightingRows > 0) {
        yyjson_mut_obj_add(root, yyjson_mut_str(doc.get(), "lighting_rows"),
                           yyjson_mut_uint(doc.get(), game.lightingRows));
    }
    if (!game.actions.empty()) {
        yyjson_mut_val* actions = yyjson_mut_arr(doc.get());
        for (const ActionSpec& spec : game.actions) {
            yyjson_mut_val* item = yyjson_mut_obj(doc.get());
            addStr(item, "name", spec.name);
            addStr(item, "kind", spec.kind.empty() ? std::string_view("button") : spec.kind);
            yyjson_mut_val* bindings = yyjson_mut_arr(doc.get());
            for (const std::string& binding : spec.bindings) {
                yyjson_mut_arr_append(
                    bindings, yyjson_mut_strncpy(doc.get(), binding.data(), binding.size()));
            }
            yyjson_mut_obj_add(item, yyjson_mut_str(doc.get(), "bindings"), bindings);
            yyjson_mut_arr_append(actions, item);
        }
        yyjson_mut_obj_add(root, yyjson_mut_str(doc.get(), "actions"), actions);
    }
    return json::write(doc.get(), YYJSON_WRITE_PRETTY | YYJSON_WRITE_NEWLINE_AT_END);
}

Result<runtime::Manifest> reachable(const runtime::Manifest& manifest,
                                    std::span<const std::string> roots) {
    std::map<Guid, const ManifestEntry*> found;
    std::vector<const ManifestEntry*> open;
    const auto visit = [&](const ManifestEntry* entry) {
        if (found.emplace(entry->guid, entry).second) {
            open.push_back(entry);
        }
    };
    for (const std::string& name : roots) {
        const auto root = rootNamed(manifest, name);
        if (!root) {
            return std::unexpected(root.error());
        }
        visit(*root);
    }
    while (!open.empty()) {
        const ManifestEntry& entry = *open.back();
        open.pop_back();
        for (const Guid& guid : manifest.dependenciesOf(entry)) {
            const ManifestEntry* dependency = manifest.find(guid);
            if (dependency == nullptr) {
                return makeError(ErrorCode::NotFound,
                                 std::format("'{}' needs {}, which is not in the manifest",
                                             runtime::Manifest::nameOf(entry), toString(guid)));
            }
            visit(dependency);
        }
    }
    runtime::Manifest out;
    for (const auto& [guid, source] : found) {
        const std::span<const Guid> dependencies = manifest.dependenciesOf(*source);
        ManifestEntry entry = *source;
        entry.dependencyOffset = static_cast<std::uint32_t>(out.dependencies.size());
        out.dependencies.insert(out.dependencies.end(), dependencies.begin(), dependencies.end());
        out.entries.push_back(entry);
    }
    return out;
}

std::string newestVersion(std::span<const std::byte> program, std::string_view prefix) {
    const std::string_view text = cooker::asText(program);
    std::array<int, 3> newest{-1, 0, 0};
    for (std::size_t at = text.find(prefix); at != std::string_view::npos;
         at = text.find(prefix, at + 1)) {
        const std::string_view rest = text.substr(at + prefix.size(), 16);
        std::array<int, 3> version{-1, 0, 0};
        const char* next = std::to_address(rest.begin());
        const char* const end = std::to_address(rest.end());
        for (int& part : version) {
            const auto [stop, error] = std::from_chars(next, end, part);
            if (error != std::errc{} || stop == end || *stop != '.') {
                break;
            }
            next = std::next(stop);
        }
        newest = std::max(newest, version);
    }
    if (newest[0] < 0) {
        return {};
    }
    return newest[2] == 0 ? std::format("{}.{}", newest[0], newest[1])
                          : std::format("{}.{}.{}", newest[0], newest[1], newest[2]);
}

Result<void> writePackage(const PackageInputs& inputs, const std::filesystem::path& directory) {
    std::error_code error;
    if (std::filesystem::exists(directory, error) && !std::filesystem::is_empty(directory, error)) {
        return makeError(ErrorCode::InvalidArgument, directory.string() + " is not empty");
    }
    const auto program = platform::readFile(inputs.program);
    if (!program) {
        return std::unexpected(program.error());
    }
    const auto manifest =
        platform::readFile(inputs.assets / "manifest.bin")
            .and_then([](const auto& bytes) { return runtime::readManifest(bytes); })
            .and_then([&](const auto& all) { return reachable(all, rootsOf(inputs.game)); });
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    const auto credits = creditsFor(inputs, *manifest);
    if (!credits) {
        return std::unexpected(credits.error());
    }
    const std::filesystem::path data = directory / "data";
    const std::filesystem::path licenses = directory / "licenses";
    const std::string name =
        inputs.game.program + (inputs.platform == Platform::Windows ? ".exe" : "");
    return makeDirectory(data / "audio")
        .and_then([&] { return makeDirectory(licenses); })
        .and_then(
            [&] { return platform::writeFileAtomic(licenses / "CREDITS.txt", bytesOf(*credits)); })
        .and_then([&] { return writeAssets(inputs, *manifest, data / "assets"); })
        .and_then([&] { return writeShaders(inputs.shaders, data / "shaders"); })
        .and_then([&] { return copyFile(inputs.hrtf, data / "audio" / inputs.hrtf.filename()); })
        .and_then([&] {
            GameDescription game = inputs.game;
            game.executable.clear(); // Of the machine that made the package.
            return platform::writeFileAtomic(data / "game.json", bytesOf(writeGameJson(game)));
        })
        .and_then([&] { return copyGiven(inputs.license, licenses / "LICENSE"); })
        .and_then([&] { return copyGiven(inputs.engineLicense, licenses / "KAGAMI_LICENSE"); })
        .and_then([&] { return copyFile(inputs.notices, licenses / "THIRD_PARTY_NOTICES.txt"); })
        .and_then([&] {
            return platform::writeFileAtomic(directory / "README.txt",
                                             bytesOf(readme(inputs, *program)));
        })
        .and_then([&] { return writeProgram(inputs, directory / name); })
        .and_then([&] { return writeVendor(inputs.vendor, directory); });
}

} // namespace kagami::exporter
