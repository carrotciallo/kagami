// SPDX-License-Identifier: Apache-2.0
#include "project.hpp"

#include "json_text.hpp"

#include <kagami/core/json.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/system.hpp>

#include <package.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <span>
#include <system_error>
#include <utility>

namespace kagami::editor {
namespace {

constexpr std::string_view kEditorAppId = "dev.kagami.editor";

[[nodiscard]] Result<void> writeTextFile(const std::filesystem::path& path, std::string_view text) {
    return platform::writeFileAtomic(path, std::as_bytes(std::span(text)),
                                     platform::Durability::Disk);
}

[[nodiscard]] std::string makeSlug(std::string_view title) {
    std::string slug;
    bool prevDash = false;
    for (const char ch : title) {
        const auto uc = static_cast<unsigned char>(ch);
        if (std::isalnum(uc) != 0) {
            slug += static_cast<char>(std::tolower(uc));
            prevDash = false;
        } else if (!slug.empty() && !prevDash) {
            slug += '-';
            prevDash = true;
        }
    }
    while (!slug.empty() && slug.back() == '-') {
        slug.pop_back();
    }
    return slug.empty() ? std::string("project") : slug;
}

[[nodiscard]] std::string escapeJson(std::string_view text) {
    const json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_val* val = yyjson_mut_strncpy(doc.get(), text.data(), text.size());
    yyjson_mut_doc_set_root(doc.get(), val);
    return json::write(doc.get(), YYJSON_WRITE_NOFLAG);
}

[[nodiscard]] Result<std::filesystem::path> findGameFile(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> found;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(dir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec) && it->path().filename().string().ends_with(".game.json")) {
            found.push_back(it->path());
        }
    }
    if (ec) {
        return makeError(ErrorCode::Io,
                         std::format("cannot scan {}: {}", dir.string(), ec.message()));
    }
    if (found.empty()) {
        return makeError(ErrorCode::NotFound,
                         std::format("no *.game.json found in {}", dir.string()));
    }
    std::ranges::sort(found);
    return found.front();
}

[[nodiscard]] std::filesystem::path normalizeProjectPath(const std::filesystem::path& path) {
    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(path, ec);
    return (!ec && !canonical.empty()) ? canonical : path.lexically_normal();
}

} // namespace

Result<ProjectInfo> createProject(const std::filesystem::path& dir, std::string_view title,
                                  ProjectTemplate tpl) {
    if (dir.empty()) {
        return makeError(ErrorCode::InvalidArgument, "project directory must not be empty");
    }
    if (title.empty()) {
        return makeError(ErrorCode::InvalidArgument, "project title must not be empty");
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return makeError(ErrorCode::Io,
                         std::format("cannot create {}: {}", dir.string(), ec.message()));
    }
    const std::string slug = makeSlug(title);
    const std::string id = "dev.kagami." + slug;
    const std::filesystem::path gameFile = dir / (slug + ".game.json");
    if (std::filesystem::exists(gameFile, ec) && !ec) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("project already exists at {}", gameFile.string()));
    }

    const std::string gameJson = std::format(R"({{
  "id": {},
  "title": {},
  "program": {},
  "version": "0.1.0",
  "roots": ["main"]
}}
)",
                                             escapeJson(id), escapeJson(title), escapeJson(slug));
    if (auto parsed = exporter::parseGame(gameJson); !parsed) {
        return std::unexpected(parsed.error());
    }

    if (const auto scene = createScene(dir, "main", tpl); !scene) {
        return std::unexpected(scene.error());
    }
    if (auto written = writeTextFile(gameFile, gameJson); !written) {
        return std::unexpected(written.error());
    }
    return openProject(gameFile);
}

Result<ProjectInfo> openProject(const std::filesystem::path& dirOrGameFile) {
    if (dirOrGameFile.empty()) {
        return makeError(ErrorCode::InvalidArgument, "project path must not be empty");
    }
    std::error_code ec;
    const bool isDir = std::filesystem::is_directory(dirOrGameFile, ec);
    if (ec) {
        return makeError(ErrorCode::NotFound,
                         std::format("cannot open {}: {}", dirOrGameFile.string(), ec.message()));
    }
    std::filesystem::path gameFile;
    if (isDir) {
        auto found = findGameFile(dirOrGameFile);
        if (!found && found.error().code == ErrorCode::NotFound) {
            const std::filesystem::path root = normalizeProjectPath(dirOrGameFile);
            return ProjectInfo{.root = root, .title = root.filename().string()};
        }
        if (!found) {
            return std::unexpected(found.error());
        }
        gameFile = std::move(*found);
    } else {
        if (!dirOrGameFile.filename().string().ends_with(".game.json")) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{} is not a *.game.json file", dirOrGameFile.string()));
        }
        gameFile = dirOrGameFile;
    }
    auto text = readText(gameFile);
    if (!text) {
        return std::unexpected(text.error());
    }
    auto desc = exporter::parseGame(*text);
    if (!desc) {
        return std::unexpected(desc.error());
    }
    const std::filesystem::path realGame = normalizeProjectPath(gameFile);
    const std::filesystem::path root = realGame.parent_path();
    return ProjectInfo{.root = root,
                       .gameFile = realGame,
                       .id = std::move(desc->id),
                       .title = std::move(desc->title),
                       .startScene = desc->roots.empty() ? std::string{} : desc->roots.front()};
}

Result<RecentProjects> RecentProjects::open(const std::filesystem::path& configRoot) {
    auto dirs = platform::userDirectories(kEditorAppId, configRoot);
    if (!dirs) {
        return std::unexpected(dirs.error());
    }
    const std::filesystem::path file = dirs->config / "recent_projects.json";
    std::vector<std::filesystem::path> entries;
    std::error_code ec;
    if (std::filesystem::exists(file, ec) && !ec) {
        auto text = readText(file);
        if (!text) {
            return std::unexpected(text.error());
        }
        auto doc = json::read(*text);
        if (!doc) {
            return std::unexpected(doc.error());
        }
        const yyjson_val* root = yyjson_doc_get_root(doc->get());
        if (!yyjson_is_arr(root)) {
            return makeError(ErrorCode::InvalidArgument,
                             "recent_projects.json: expected an array of paths");
        }
        for (std::size_t i = 0; i < yyjson_arr_size(root) && entries.size() < kMaxEntries; ++i) {
            const yyjson_val* item = yyjson_arr_get(root, i);
            if (yyjson_is_str(item)) {
                entries.emplace_back(std::string_view(yyjson_get_str(item), yyjson_get_len(item)));
            }
        }
    }
    return RecentProjects(file, std::move(entries));
}

void RecentProjects::add(const std::filesystem::path& projectPath) {
    if (projectPath.empty()) {
        return;
    }
    const std::filesystem::path normalized = normalizeProjectPath(projectPath);
    std::erase(entries_, normalized);
    entries_.insert(entries_.begin(), normalized);
    if (entries_.size() > kMaxEntries) {
        entries_.resize(kMaxEntries);
    }
}

void RecentProjects::remove(const std::filesystem::path& projectPath) {
    const std::filesystem::path normalized = normalizeProjectPath(projectPath);
    std::erase(entries_, normalized);
}

Result<void> RecentProjects::save() const {
    const json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    if (!doc) {
        return makeError(ErrorCode::OutOfMemory, "cannot allocate recent projects JSON");
    }
    yyjson_mut_val* arr = yyjson_mut_arr(doc.get());
    yyjson_mut_doc_set_root(doc.get(), arr);
    for (const std::filesystem::path& entry : entries_) {
        const std::string str = entry.generic_string();
        yyjson_mut_arr_add_strncpy(doc.get(), arr, str.data(), str.size());
    }
    std::string out = json::write(doc.get(), YYJSON_WRITE_PRETTY_TWO_SPACES);
    if (out.empty()) {
        return makeError(ErrorCode::OutOfMemory, "cannot serialize recent projects JSON");
    }
    out += '\n';
    return writeTextFile(path_, out);
}

} // namespace kagami::editor
