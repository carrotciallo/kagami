// SPDX-License-Identifier: Apache-2.0
// The interface that the user edits, over the scene (RFC 0006 §4 ED6): as its text is now, in the
// language that the document panel says. Nothing is bound: what the game would hide shows too.
#include "config.hpp"
#include "editor.hpp"
#include "json_text.hpp"
#include "theme.hpp"

#include <kagami/core/log.hpp>

#include <utility>

namespace kagami::editor {
namespace {

[[nodiscard]] const SourceDocument* interfaceOf(const Editor& e) {
    const SourceDocument* open = e.shell->panelShown("document") ? e.documents.shown() : nullptr;
    const bool shown = open != nullptr && open->kind() == "ui" && !open->isMeta();
    return shown && !e.play && e.pipelinesReady ? open : nullptr;
}

[[nodiscard]] Result<std::unique_ptr<UiPreview>> prepare(Editor& e) {
    const auto game = readGame(e);
    if (!game) {
        return std::unexpected(game.error());
    }
    auto actions = player::buildActionMap(*game);
    if (!actions) {
        return std::unexpected(actions.error());
    }
    auto with = loadInterface(e, game->fonts);
    if (!with) {
        return std::unexpected(with.error());
    }
    if (with->quads == nullptr) {
        e.shell->tell(e.shell->say("Without \"fonts\" in the game file there is no preview",
                                   "游戏描述文件里没有 \"fonts\"，无法预览界面"),
                      widgets::Toasts::Tone::Warning);
    }
    return std::make_unique<UiPreview>(
        UiPreview{.with = std::move(*with), .actions = std::move(*actions)});
}

/// A text that the game would not take leaves the last picture.
void read(const Editor& e, UiPreview& preview, const std::string& text) {
    auto ui = runtime::UiRuntime::load(text, *preview.with.fonts, preview.actions);
    if (!ui) {
        return; // The document tells why.
    }
    ui->loadImages(e.assets, *preview.with.quads);
    preview.ui = std::move(*ui);
}

void draw(Editor& e, const UiPreview& preview, runtime::UiRuntime& ui,
          const std::string& selected) {
    if (!preview.shown.locale.empty()) {
        ui.setLocale(preview.shown.locale);
    }
    const double scale = e.window->contentScale();
    ui.layout({.width = preview.shown.extent.width,
               .height = preview.shown.extent.height,
               .scale = scale});
    render_2d::QuadBatcher& quads = *preview.with.quads;
    quads.clear();
    ui.tree().draw(quads);
    if (const auto rect = ui.tree().rect(ui.tree().find(selected)); rect && !selected.empty()) {
        constexpr float kEdge = 1.5F;
        quads.rounded(*rect, 0.0F, widgets::theme::kAccent, kEdge * static_cast<float>(scale));
    }
    e.redraw.overlayChanged();
}

} // namespace

void followInterface(Editor& e) {
    const SourceDocument* open = interfaceOf(e);
    if (open == nullptr) {
        if (std::exchange(e.uiPreview, nullptr) != nullptr) {
            e.redraw.overlayChanged();
        }
        return;
    }
    if (e.uiPreview == nullptr) {
        auto preview = prepare(e);
        if (!preview) {
            refuse(e, preview.error());
        }
        e.uiPreview = preview ? std::move(*preview) : std::make_unique<UiPreview>();
    }
    UiPreview& preview = *e.uiPreview;
    if (preview.with.quads == nullptr) {
        return;
    }
    const DocumentPanel& panel = e.shell->documents();
    UiPreview::Shown now{.text = open->document().text(),
                         .locale = panel.locale(),
                         .part = panel.place(),
                         .extent = e.shell->sceneRect().extent};
    if (now == preview.shown) {
        return;
    }
    if (now.text != preview.shown.text) {
        read(e, preview, now.text);
    }
    preview.shown = std::move(now);
    if (preview.ui) {
        const auto id = jsonAt(preview.shown.text, preview.shown.part + "/id");
        draw(e, preview, *preview.ui, fromJsonString(id.value_or("")).value_or(""));
    }
}

} // namespace kagami::editor
