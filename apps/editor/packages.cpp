// SPDX-License-Identifier: Apache-2.0
// Packages of the open project.
#include "editor.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <iterator>
#include <utility>

namespace kagami::editor {

using Tone = widgets::Toasts::Tone;

void perform(Editor& e, const MakePackages& request) {
    if (!e.workspace || e.packaging) {
        return; // The one before is not done.
    }
    if (findPlayers(e.options.players).empty()) {
        e.shell->tell(e.shell->say("There is no player for packages. Build the preset \"ship\"",
                                   "没有用于打包的播放器，请先构建 ship 预设"),
                      Tone::Danger);
        return;
    }
    if ((e.file && e.file->document().modified()) || e.documents.modified()) {
        e.shell->tell(e.shell->say("The package has the files as they were saved",
                                   "发行包使用上次保存的文件"),
                      Tone::Warning);
    }
    e.workspace->refresh(); // What was saved a moment ago comes too.
    e.packaging = Packaging{.out = request.out, .done = {}};
    e.shell->tell(e.shell->say("Packaging…", "正在打包…"), Tone::Info);
}

void followPackages(Editor& e) {
    if (!e.packaging) {
        return;
    }
    if (!e.packaging->done.valid()) {
        if (e.workspace->cooking()) {
            return;
        }
        if (e.workspace->problem()) {
            refuse(e, *e.workspace->problem());
            e.packaging.reset();
            return;
        }
        PackageRequest request{.project = e.workspace->info(),
                               .cooked = e.workspace->cooked(),
                               .broken = {},
                               .hrtf = KAGAMI_DEFAULT_HRTF,
                               .engineLicenses = KAGAMI_ENGINE_LICENSES,
                               .out = e.packaging->out};
        std::ranges::copy_if(e.workspace->sources(), std::back_inserter(request.broken),
                             [](const SourceAsset& source) { return !source.error.empty(); });
        e.packaging->done =
            std::async(std::launch::async,
                       [request = std::move(request), players = findPlayers(e.options.players)] {
                           std::vector<Result<Package>> packages;
                           packages.reserve(players.size());
                           for (const PlayerKit& player : players) {
                               packages.push_back(writePackage(request, player));
                           }
                           return packages;
                       });
        return;
    }
    if (e.packaging->done.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return;
    }
    for (const Result<Package>& package : e.packaging->done.get()) {
        if (!package) {
            refuse(e, package.error());
            continue;
        }
        const std::string where = package->directory.string();
        e.log->add({.source = "package", .text = where, .file = package->directory});
        e.shell->tell(e.shell->say("Packaged: ", "已打包：") + where, Tone::Good);
        if (!package->credited) {
            e.log->add({.level = LogLevel::Warn,
                        .source = "package",
                        .text = e.shell->say(
                            "The project has no licenses.json: CREDITS.txt says that its assets "
                            "are your own works",
                            "项目没有 licenses.json：CREDITS.txt 会声明其中资产都是你自己的作品")});
        }
    }
    e.packaging.reset();
}

} // namespace kagami::editor
