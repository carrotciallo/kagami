// SPDX-License-Identifier: Apache-2.0
// kagami_cook: cooks a source tree into a manifest plus content-addressed artifacts.
//
//   kagami_cook --source <dir> --out <dir> [--search-path <dir>]... [--watch] [--verify]
//
// --verify hashes the artifacts of unchanged sources too and re-cooks damaged ones (otherwise
// only their sizes are checked). With --watch it re-cooks after every settled change below the
// source root; the runtime picks up the rewritten manifest at its next frame boundary.

#include "cooker.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/file_watcher.hpp>

#include <chrono>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

namespace {

using namespace std::chrono_literals;

void report(const kagami::cooker::CookStats& stats) {
    kagami::logInfo("cooked: {} hit, {} miss, {} removed, {} failed, {} written", stats.hits,
                    stats.misses, stats.removed, stats.failed, stats.written);
}

int watch(kagami::cooker::Cooker& cooker, kagami::platform::FileWatcher& watcher) {
    kagami::logInfo("watching {}", cooker.options().sourceRoot.string());
    for (;;) {
        std::this_thread::sleep_for(200ms);
        if (!watcher.poll()) {
            continue;
        }
        // Let a burst of writes (an editor's save, a copy) settle before cooking. The deadline
        // bounds the wait: a watcher missing a directory keeps reporting, and is rescanned by
        // cooking every few seconds instead of never.
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        std::this_thread::sleep_for(200ms);
        while (watcher.poll() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(200ms);
        }
        auto stats = cooker.cookAll();
        if (!stats) {
            kagami::logError("{}", stats.error().message);
            continue;
        }
        report(*stats);
    }
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    kagami::cooker::CookOptions options;
    bool watchMode = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--source" && i + 1 < args.size()) {
            options.sourceRoot = args[++i];
        } else if (arg == "--out" && i + 1 < args.size()) {
            options.outDir = args[++i];
        } else if (arg == "--search-path" && i + 1 < args.size()) {
            options.searchPaths.emplace_back(args[++i]);
        } else if (arg == "--watch") {
            watchMode = true;
        } else if (arg == "--verify") {
            options.verifyArtifacts = true;
        } else {
            kagami::logError(
                "usage: kagami_cook --source <dir> --out <dir> [--search-path <dir>]... "
                "[--watch] [--verify]");
            return 2;
        }
    }
    if (options.sourceRoot.empty() || options.outDir.empty()) {
        kagami::logError("kagami_cook: --source and --out are required");
        return 2;
    }
    options.deferGarbageCollection = watchMode;
    auto jobs = kagami::JobSystem::create({});
    if (!jobs) {
        kagami::logError("{}", jobs.error().message);
        return 1;
    }
    options.jobs = jobs->get();
    auto cooker = kagami::cooker::Cooker::open(std::move(options));
    if (!cooker) {
        kagami::logError("{}", cooker.error().message);
        return 1;
    }
    // The watch starts before the first cook, so an edit made while it reads sources is seen.
    std::optional<kagami::platform::FileWatcher> watcher;
    if (watchMode) {
        auto created = kagami::platform::FileWatcher::create(cooker->options().sourceRoot);
        if (!created) {
            kagami::logError("{}", created.error().message);
            return 1;
        }
        watcher.emplace(std::move(*created));
    }
    auto stats = cooker->cookAll();
    if (!stats) {
        kagami::logError("{}", stats.error().message);
        return 1;
    }
    report(*stats);
    if (watcher) {
        return watch(*cooker, *watcher);
    }
    return stats->failed == 0 ? 0 : 1;
}
