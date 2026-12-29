// SPDX-License-Identifier: Apache-2.0
#include "workspace.hpp"

#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

namespace kagami::editor {
namespace {

/// Of a change that comes in several steps.
constexpr std::uint64_t kSettleTime = 200'000'000;

} // namespace

Workspace::Workspace(Desc desc, platform::FileWatcher watcher)
    : info_(std::move(desc.info)), cooked_(std::move(desc.cooked)),
      searchPaths_(std::move(desc.searchPaths)), watcher_(std::move(watcher)),
      cook_({.sourceRoot = info_.root,
             .outDir = cooked_,
             .searchPaths = searchPaths_,
             .jobs = desc.jobs}) {}

Result<std::unique_ptr<Workspace>> Workspace::open(Desc desc) {
    auto watcher = platform::FileWatcher::create(desc.info.root);
    if (!watcher) {
        return std::unexpected(watcher.error());
    }
    cooker::collectGarbage(desc.cooked); // Nobody reads the output yet.
    std::unique_ptr<Workspace> out(new Workspace(std::move(desc), std::move(*watcher)));
    out->refresh();
    return out;
}

bool Workspace::hasOutput() const {
    std::error_code error;
    return std::filesystem::exists(cooked_ / "manifest.bin", error);
}

const SourceAsset* Workspace::find(const Guid& guid) const {
    const auto found = std::ranges::find(sources_, guid, &SourceAsset::guid);
    return found == sources_.end() || guid.isNull() ? nullptr : &*found;
}

runtime::PrefabResolver Workspace::prefabs() const {
    return [files = files_](const Guid& guid) -> Result<std::string> {
        const auto file = files->find(guid);
        if (file == files->end()) {
            return makeError(ErrorCode::NotFound, "no such prefab: " + toString(guid));
        }
        return platform::readFile(file->second).transform([](const std::vector<std::byte>& bytes) {
            std::string text(bytes.size(), '\0');
            std::ranges::transform(bytes, text.begin(),
                                   [](std::byte b) { return std::to_integer<char>(b); });
            return text;
        });
    };
}

void Workspace::setSources(std::vector<SourceAsset> sources) {
    sources_ = std::move(sources);
    files_->clear();
    for (const SourceAsset& source : sources_) {
        files_->emplace(source.guid, source.sourcePath);
    }
}

void Workspace::refresh() {
    std::map<std::string, std::string> errors; // They stay until the cook says otherwise.
    for (const SourceAsset& source : sources_) {
        errors.emplace(source.relativePath, source.error);
    }
    std::vector<SourceAsset> sources = scanSourceAssets(info_.root, searchPaths_);
    for (SourceAsset& source : sources) {
        if (const auto known = errors.find(source.relativePath);
            known != errors.end() && source.error.empty()) {
            source.error = known->second;
        }
    }
    setSources(std::move(sources));
    cook_.requestCook();
}

std::optional<CookSummary> Workspace::poll(std::uint64_t now) {
    if (watcher_.poll() && !changed_) { // A later change starts another cook.
        changed_ = now;
    }
    if (changed_ && now - *changed_ >= kSettleTime) {
        changed_.reset();
        cook_.requestCook();
    }
    auto summary = cook_.pollCompletion();
    if (summary) {
        problem_ = summary->fatalError;
        if (!problem_) {
            setSources(std::exchange(summary->sources, {}));
        }
    }
    return summary;
}

} // namespace kagami::editor
