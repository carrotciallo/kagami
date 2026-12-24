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
    return creditsOf(files, inputs.assetLicenses);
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
        "If the game does not start, run it from a terminal with --selftest. It says what is\n"
        "wrong, and the log has the details.\n";
    return text;
}

} // namespace

Result<GameDescription> parseGame(std::string_view json) {
    const auto doc = json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    cooker::Members m(root, "game", {"id", "title", "program", "version", "roots"});
    GameDescription game{.id = std::string(m.text("id")),
                         .title = std::string(m.text("title")),
                         .program = std::string(m.text("program")),
                         .version = std::string(m.text("version")),
                         .roots = {}};
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    const yyjson_val* roots = yyjson_obj_get(root, "roots");
    for (std::size_t i = 0; i < yyjson_arr_size(roots); ++i) {
        const yyjson_val* name = yyjson_arr_get(roots, i);
        game.roots.emplace_back(yyjson_is_str(name) ? yyjson_get_str(name) : "");
    }
    if (game.id.empty() || game.title.empty() || !plainName(game.program) ||
        !plainName(game.version) || game.roots.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "game: needs an id, a title, a program and a version of [a-z0-9._-], and "
                         "the names of its root assets");
    }
    return game;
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
            .and_then([&](const auto& all) { return reachable(all, inputs.game.roots); });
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
        .and_then([&] { return copyFile(inputs.license, licenses / "LICENSE"); })
        .and_then([&] { return copyFile(inputs.notices, licenses / "THIRD_PARTY_NOTICES.txt"); })
        .and_then([&] {
            return platform::writeFileAtomic(directory / "README.txt",
                                             bytesOf(readme(inputs, *program)));
        })
        .and_then([&] { return writeProgram(inputs, directory / name); })
        .and_then([&] { return writeVendor(inputs.vendor, directory); });
}

} // namespace kagami::exporter
