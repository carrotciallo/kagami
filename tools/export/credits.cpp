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

[[nodiscard]] Result<const Work*> workOf(const Licenses& licenses, const std::string& path) {
    const auto of = [&](const Work& work) {
        return std::ranges::any_of(work.paths, [&](const auto& p) { return matches(p, path); });
    };
    for (const Work& work : licenses.works) {
        if (of(work)) {
            return &work;
        }
    }
    return makeError(ErrorCode::NotFound,
                     std::format("licenses.json has no entry for the asset '{}'", path));
}

} // namespace

Result<std::string> creditsOf(std::span<const std::filesystem::path> files,
                              const std::filesystem::path& licenses) {
    const auto parsed = platform::readFile(licenses).and_then(
        [](const std::vector<std::byte>& bytes) { return parseLicenses(bytes); });
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    std::error_code error;
    const std::filesystem::path root =
        std::filesystem::weakly_canonical(licenses, error).parent_path();
    std::set<const Work*> used;
    for (const std::filesystem::path& file : files) {
        const auto path = std::filesystem::weakly_canonical(file, error).lexically_relative(root);
        const auto work = workOf(*parsed, path.generic_string());
        if (!work) {
            return std::unexpected(work.error());
        }
        used.insert(*work);
    }
    std::string text = "This game contains works by others and by its authors:\n";
    std::set<std::string> texts;
    for (const Work& work : parsed->works) {
        if (!used.contains(&work)) {
            continue;
        }
        text +=
            std::format("\n{}\n    by {}\n    {}\n    License: {}, {}\n", work.title, work.author,
                        work.source, work.license, parsed->addresses.at(work.license));
        if (!work.changes.empty()) {
            text += std::format("    Changes: {}\n", work.changes);
        }
        if (!work.copyright.empty()) {
            text += std::format("    {}\n", work.copyright);
        }
        if (!work.text.empty()) {
            texts.insert(work.text);
        }
    }
    for (const std::string& name : texts) {
        const auto license = platform::readFile(root / name);
        if (!license) {
            return std::unexpected(license.error());
        }
        text += std::format("\n{}\n\n{}", std::string(80, '='), cooker::asText(*license));
    }
    return text;
}

} // namespace kagami::exporter
