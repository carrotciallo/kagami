// SPDX-License-Identifier: Apache-2.0
#include "credits.hpp"

#include "json_members.hpp"

#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cstddef>
#include <format>
#include <map>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace kagami::exporter {
namespace {

struct Work {
    std::string title;
    std::string author;
    std::string source;
    std::string license;
    std::string changes;
    std::string copyright;
    std::string text; ///< File with the license, if it has to go with the work.
    std::vector<std::string> paths;
};

struct Licenses {
    std::filesystem::path root; ///< Where the paths of the works start.
    std::map<std::string, std::string, std::less<>> addresses; ///< Of the permitted licenses.
    std::vector<Work> works;
};

/// `*` in the pattern stands for any text.
[[nodiscard]] bool matches(std::string_view pattern, std::string_view path) {
    const std::size_t star = pattern.find('*');
    if (star == std::string_view::npos) {
        return pattern == path;
    }
    const std::string_view head = pattern.substr(0, star);
    const std::string_view tail = pattern.substr(star + 1);
    return path.size() >= head.size() + tail.size() && path.starts_with(head) &&
           path.ends_with(tail);
}

[[nodiscard]] Result<Work> parseWork(const yyjson_val* json, const std::string& where) {
    cooker::Members m(
        json, where,
        {"title", "paths", "author", "source", "license", "changes", "copyright", "text"});
    Work work{.title = std::string(m.text("title")),
              .author = std::string(m.text("author")),
              .source = std::string(m.text("source")),
              .license = std::string(m.text("license")),
              .changes = std::string(m.text("changes")),
              .copyright = std::string(m.text("copyright")),
              .text = std::string(m.text("text")),
              .paths = {}};
    auto parsed = m.result().and_then([&] {
        return cooker::eachOf(json, "paths", where,
                              [&](const yyjson_val* path, const std::string& at) -> Result<void> {
                                  if (!yyjson_is_str(path)) {
                                      return cooker::invalid(at, "expected a string");
                                  }
                                  work.paths.emplace_back(yyjson_get_str(path));
                                  return {};
                              });
    });
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    if (work.title.empty() || work.author.empty() || work.source.empty()) {
        return cooker::invalid(where, "needs a title, an author and a source");
    }
    return work;
}

[[nodiscard]] Result<Licenses> parseLicenses(std::span<const std::byte> bytes) {
    const auto doc = cooker::parseJson(bytes, "licenses.json");
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    Licenses out;
    auto parsed = cooker::eachOf(
        root, "assets", "", [&](const yyjson_val* json, const std::string& where) -> Result<void> {
            auto work = parseWork(json, where);
            if (!work) {
                return std::unexpected(work.error());
            }
            const yyjson_val* address =
                yyjson_obj_get(yyjson_obj_get(root, "licenses"), work->license.c_str());
            if (!yyjson_is_str(address)) {
                return cooker::invalid(where, "no permitted license");
            }
            out.addresses.emplace(work->license, yyjson_get_str(address));
            out.works.push_back(std::move(*work));
            return {};
        });
    return parsed.transform([&] { return std::move(out); });
}

/// `file` as a path below the canonical `root`; empty if it is not there.
[[nodiscard]] std::string pathBelow(const std::filesystem::path& file,
                                    const std::filesystem::path& root) {
    const std::string path = file.lexically_relative(root).generic_string();
    return path == "." || path.starts_with("..") ? std::string{} : path;
}

[[nodiscard]] const Work* workOf(const Licenses& licenses, const std::filesystem::path& file) {
    const std::string path = pathBelow(file, licenses.root);
    const auto work = std::ranges::find_if(licenses.works, [&](const Work& each) {
        return !path.empty() && std::ranges::any_of(each.paths, [&](const auto& pattern) {
            return matches(pattern, path);
        });
    });
    return work != licenses.works.end() ? &*work : nullptr;
}

/// The works in `licenses` that `used` has, and the names of the texts that go with them.
[[nodiscard]] std::string entriesOf(const Licenses& licenses, const std::set<const Work*>& used,
                                    std::set<std::filesystem::path>& texts) {
    std::string text;
    for (const Work& work : licenses.works) {
        if (!used.contains(&work)) {
            continue;
        }
        text +=
            std::format("\n{}\n    by {}\n    {}\n    License: {}, {}\n", work.title, work.author,
                        work.source, work.license, licenses.addresses.at(work.license));
        if (!work.changes.empty()) {
            text += std::format("    Changes: {}\n", work.changes);
        }
        if (!work.copyright.empty()) {
            text += std::format("    {}\n", work.copyright);
        }
        if (!work.text.empty()) {
            texts.insert(licenses.root / work.text);
        }
    }
    return text;
}

} // namespace

Result<std::string> creditsOf(std::span<const std::filesystem::path> files,
                              std::span<const std::filesystem::path> licenses,
                              const std::filesystem::path& own) {
    std::error_code error;
    const auto canonical = [&](const std::filesystem::path& path) {
        return std::filesystem::weakly_canonical(path, error);
    };
    std::vector<Licenses> lists;
    lists.reserve(licenses.size());
    for (const std::filesystem::path& file : licenses) {
        auto parsed = platform::readFile(file).and_then(
            [](const std::vector<std::byte>& bytes) { return parseLicenses(bytes); });
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        parsed->root = canonical(file).parent_path();
        lists.push_back(std::move(*parsed));
    }
    std::set<const Work*> used;
    bool others = false; // Of the authors.
    for (const std::filesystem::path& file : files) {
        const std::filesystem::path path = canonical(file);
        const Work* work = nullptr;
        for (const Licenses& list : lists) {
            work = work != nullptr ? work : workOf(list, path);
        }
        if (work != nullptr) {
            used.insert(work);
        } else if (!own.empty() && !pathBelow(path, canonical(own)).empty()) {
            others = true;
        } else {
            return makeError(ErrorCode::NotFound,
                             std::format("licenses.json has no entry for the asset '{}'",
                                         path.generic_string()));
        }
    }
    std::string text = "This game contains works by others and by its authors:\n";
    std::set<std::filesystem::path> texts;
    for (const Licenses& list : lists) {
        text += entriesOf(list, used, texts);
    }
    if (others) {
        text += "\nAll other works in it are by the authors of the game.\n";
    }
    for (const std::filesystem::path& file : texts) {
        const auto license = platform::readFile(file);
        if (!license) {
            return std::unexpected(license.error());
        }
        text += std::format("\n{}\n\n{}", std::string(80, '='), cooker::asText(*license));
    }
    return text;
}

} // namespace kagami::exporter
