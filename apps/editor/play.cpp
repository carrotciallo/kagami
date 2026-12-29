// SPDX-License-Identifier: Apache-2.0
#include "play.hpp"

#include "editor.hpp"
#include "json_text.hpp"
#include "package.hpp"
#include "parse_number.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/settings.hpp>

#include <algorithm>
#include <format>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::editor {
namespace {

using Tone = widgets::Toasts::Tone;

/// The panels follow the play world this often.
constexpr std::uint64_t kFollowInterval = 250'000'000;

void openDevices(Editor& e, Play& play) {
    if (auto sound = app::openSound(*e.jobs, KAGAMI_DEFAULT_HRTF)) {
        play.sound = std::move(*sound);
    } else {
        logWarn("play: no sound: {}", sound.error().message);
    }
    if (auto pads = platform::Gamepads::create()) {
        play.gamepads = std::move(*pads);
    } else {
        logWarn("play: no gamepads: {}", pads.error().message);
    }
}

/// The panels show the world that is seen now.
void showWorldOf(Editor& e, const Play* play) {
    std::vector<runtime::Entity> selection = e.shell->selection();
    if (play != nullptr) {
        e.shell->setScene(play->session->world().registry(), nullptr, {});
    } else {
        showWorld(e);
    }
    std::erase_if(selection,
                  [&](runtime::Entity entity) { return !shownWorld(e).registry().alive(entity); });
    e.shell->select(std::move(selection));
    e.builder.invalidateHistory();
    e.fly.reset();
    e.redraw.sceneChanged();
}

void showState(Editor& e) {
    PlayState state = PlayState::None;
    if (e.play) {
        state = e.play->session->paused() ? PlayState::Paused : PlayState::Running;
    }
    e.shell->showPlay(state, e.program.valid());
}

void setFocused(Editor& e, bool focused) {
    if (std::exchange(e.play->focused, focused) && !focused) {
        // The game lets go of the keys that are down.
        e.play->session->pushEvent(platform::WindowEvent{.payload = platform::FocusEvent{false}});
    }
}

void toggle(Editor& e) {
    if (e.play && !e.play->sequence.isNull()) {
        const auto* sequence =
            e.play->session->world().registry().get<runtime::Sequence>(e.play->director);
        perform(e, Rehearse{.time = sequence->time, .run = e.play->session->paused()});
        return;
    }
    if (e.play) {
        pausePlay(e, !e.play->session->paused());
        return;
    }
    if (!e.file || e.library == nullptr) {
        return;
    }
    const auto started = readGame(e).and_then([&](exporter::GameDescription game) {
        return startPlay(e, std::move(game), e.world.registry());
    });
    if (!started) {
        refuse(e, started.error());
        return;
    }
    e.shell->tell(e.shell->say("The keys go to the game; Escape gives them back",
                               "按键已交给游戏，按 Esc 收回"),
                  Tone::Info);
}

/// Writes the entities as they are in the play world into the document.
void takeOver(Editor& e, const std::vector<runtime::Entity>& entities) {
    const auto& level = e.play->session->world().registry().resource<runtime::Level>();
    runtime::EditScene edit;
    for (const runtime::Entity entity : entities) {
        // Another level gives the same numbers to others.
        if (level.scene != e.play->scene || !e.world.registry().alive(entity)) {
            continue;
        }
        if (auto snapshot = e.play->session->extractEntitySnapshot(entity)) {
            std::ranges::move(snapshot->components, std::back_inserter(edit.components));
        }
    }
    if (edit.components.empty()) {
        e.shell->tell(e.shell->say("Only the game has made these entities",
                                   "这些实体是游戏运行时创建的，文档里没有"),
                      Tone::Warning);
        return;
    }
    const auto applied = e.file->document().apply(
        e.world, {.name = e.shell->say("Take over from the game", "采用试玩中的状态")}, edit);
    followed(e, applied);
    if (applied) {
        e.shell->tell(e.shell->say("Taken over into the scene", "已写入场景"), Tone::Good);
    }
}

/// Starts the program that the project names, or ends it.
void toggleProgram(Editor& e) {
    if (e.program.valid()) {
        e.program.terminate();
        e.program = {};
        return;
    }
    const auto game = readGame(e);
    if (!game) {
        refuse(e, game.error());
        return;
    }
    if (game->executable.empty()) {
        e.shell->tell(e.shell->say("The game file names no \"executable\"",
                                   "游戏描述文件里没有 \"executable\""),
                      Tone::Warning);
        return;
    }
    if (e.file && e.file->document().modified()) {
        e.shell->tell(e.shell->say("The program plays the scene as it was saved",
                                   "程序运行的是上次保存的场景"),
                      Tone::Info);
    }
    const std::filesystem::path& root = e.workspace->info().root;
    auto program =
        platform::ChildProcess::spawn({.program = root / game->executable,
                                       .args = {"--assets", e.workspace->cooked().string()},
                                       .workingDirectory = root});
    if (!program) {
        refuse(e, program.error());
        return;
    }
    e.program = std::move(*program);
    e.programText.clear();
}

/// The whole lines among what the program has written go to the console.
void hearProgram(Editor& e) {
    if (!e.program.valid()) {
        return;
    }
    const auto ended = e.program.pollExit();
    e.programText += e.program.readOutput();
    if (ended && !e.programText.empty() && !e.programText.ends_with('\n')) {
        e.programText += '\n';
    }
    std::size_t from = 0;
    for (std::size_t end = e.programText.find('\n'); end != std::string::npos;
         end = e.programText.find('\n', from)) {
        e.log->add({.source = "program", .text = e.programText.substr(from, end - from)});
        from = end + 1;
    }
    e.programText.erase(0, from);
    if (ended) {
        e.log->add({.level = *ended == 0 ? LogLevel::Info : LogLevel::Error,
                    .source = "program",
                    .text = std::format("exit code {}", *ended)});
        e.program = {};
        showState(e);
    }
}

/// The world says "name: what" or "name: name:12: what". Names are those of the assets here.
[[nodiscard]] ConsolePanel::Line lineOf(const Editor& e, const runtime::ScriptError& error) {
    ConsolePanel::Line line{.level = LogLevel::Error, .source = "script", .text = error.message};
    const std::string_view text = error.message;
    const std::string_view name = text.substr(0, text.find(':'));
    const std::span<const SourceAsset> sources = e.workspace->sources();
    const auto source = std::ranges::find_if(sources, [&](const SourceAsset& each) {
        return each.kind == "script" && toString(each.guid) == name;
    });
    if (source == sources.end() || name.size() + 2 > text.size()) {
        return line;
    }
    line.file = source->sourcePath;
    std::string_view what = text.substr(name.size() + 2);
    if (what.starts_with(name)) {
        what.remove_prefix(std::min(name.size() + 1, what.size()));
        const std::string_view number = what.substr(0, what.find(':'));
        line.line = app::parseNumber<std::uint32_t>(number).value_or(0);
        what.remove_prefix(std::min(number.size() + 2, what.size()));
    }
    line.text = what;
    return line;
}

} // namespace

bool playing(const Editor& e) {
    return e.play && !e.play->session->paused();
}

runtime::World& shownWorld(Editor& e) {
    return e.play ? e.play->session->world() : e.world;
}

Result<exporter::GameDescription> readGame(const Editor& e) {
    const std::filesystem::path& file = e.workspace->info().gameFile;
    if (file.empty()) {
        return exporter::GameDescription{};
    }
    return readText(file).and_then(
        [](const std::string& text) { return exporter::parseGame(text); });
}

Result<GameInterface> loadInterface(Editor& e, std::string_view fonts) {
    const auto* set = e.assets.manifest().findByName(fonts);
    if (fonts.empty() || set == nullptr) {
        return GameInterface{};
    }
    return runtime::UiFonts::load(e.assets, set->guid)
        .and_then([&](runtime::UiFonts loaded) -> Result<GameInterface> {
            GameInterface out{.fonts = std::make_unique<runtime::UiFonts>(std::move(loaded))};
            out.glyphs = std::make_unique<render_2d::GlyphAtlas>(out.fonts->library(), *e.jobs);
            auto quads =
                render_2d::QuadBatcher::create(*e.device, e.options.shaders, out.glyphs.get());
            if (!quads) {
                return std::unexpected(quads.error());
            }
            out.quads = std::move(*quads);
            return out;
        });
}

Result<void> startPlay(Editor& e, exporter::GameDescription game, runtime::Registry scene) {
    auto play = std::make_unique<Play>();
    auto interface = loadInterface(e, game.fonts);
    if (!interface) {
        return std::unexpected(interface.error());
    }
    play->ui = std::move(*interface);
    openDevices(e, *play);
    play->scene = scene.resource<runtime::Level>().scene;
    auto session =
        player::PlaySession::fromRegistry({.game = std::move(game),
                                           .scene = std::move(scene),
                                           .jobs = e.jobs.get(),
                                           .library = e.library.get(),
                                           .assets = &e.assets,
                                           .fonts = play->ui.fonts.get(),
                                           .quads = play->ui.quads.get(),
                                           .audio = play->sound ? &play->sound->player : nullptr});
    if (!session) {
        return std::unexpected(session.error());
    }
    play->session = std::move(*session);
    play->session->setLocale(platform::userLocale());
    play->last = platform::monotonicNanoseconds();
    e.play = std::move(play);
    showWorldOf(e, e.play.get());
    return {};
}

void pausePlay(Editor& e, bool paused) {
    e.play->session->setPaused(paused);
    e.play->last = platform::monotonicNanoseconds();
    setFocused(e, !paused);
    e.fly.reset();
    e.shell->reload();
    e.redraw.sceneChanged();
    showState(e);
}

void stopPlay(Editor& e) {
    if (!e.play) {
        return;
    }
    // Its quads may be in the frame on its way.
    if (const auto idle = e.device->waitIdle(); !idle) {
        logError("play: {}", idle.error().message);
    }
    e.play.reset();
    showWorldOf(e, nullptr);
    showState(e);
    placeImported(e);
}

void perform(Editor& e, const PlayAction& action) {
    if (!e.workspace) {
        return;
    }
    switch (action.kind) {
    case PlayAction::Kind::Toggle:
        toggle(e);
        break;
    case PlayAction::Kind::Step:
        if (e.play) {
            if (!e.play->session->paused()) {
                pausePlay(e, true);
            }
            if (const auto stepped = e.play->session->stepOne(); !stepped) {
                refuse(e, stepped.error());
            }
            e.shell->reload();
            e.redraw.sceneChanged();
        }
        break;
    case PlayAction::Kind::Stop:
        stopPlay(e);
        break;
    case PlayAction::Kind::TakeOver:
        if (e.play) {
            takeOver(e, action.entities);
        }
        break;
    case PlayAction::Kind::Program:
        toggleProgram(e);
        break;
    }
    showState(e);
}

void followPlay(Editor& e, std::uint64_t now) {
    hearProgram(e);
    if (!e.play) {
        return;
    }
    Play& play = *e.play;
    if (play.gamepads) {
        std::vector<platform::GamepadEvent> events;
        play.gamepads->poll(events);
        for (const platform::GamepadEvent& event : events) {
            play.session->pushEvent(event);
        }
    }
    const std::uint64_t elapsed = now - std::exchange(play.last, now);
    if (play.session->updateLevel(e.assets, *e.renderer, e.builder, app::kLoadPerFrame)) {
        showWorldOf(e, &play);
    }
    if (play.session->advance(now, elapsed)) {
        e.shell->tell(e.shell->say("The physics cannot go on; stop and look at the console",
                                   "物理模拟无法继续，请停止试玩并查看控制台"),
                      Tone::Danger);
        pausePlay(e, true);
    }
    const auto failed = play.session->takeNewScriptErrors();
    for (const runtime::ScriptError& error : failed) {
        e.log->add(lineOf(e, error));
    }
    // Once, for a script that fails does so in each tick.
    if (!failed.empty() &&
        std::exchange(play.failed, failed.back().message) != failed.back().message) {
        const ConsolePanel::Line line = lineOf(e, failed.back());
        e.shell->tell(std::format("{}:{}: {}", line.file.filename().string(), line.line, line.text),
                      Tone::Danger);
    }
    if (playing(e)) {
        e.redraw.sceneChanged();
        // A field that is being dragged keeps its place.
        const render_2d::UiTree& tree = e.shell->tree();
        const auto* focused = tree.describe(tree.focused());
        const bool writing = focused != nullptr && focused->kind == render_2d::UiKind::TextField;
        if (now - play.shown > kFollowInterval && !tree.captured().isValid() && !writing) {
            play.shown = now;
            e.shell->reload();
        }
    }
}

bool routePlay(Editor& e, const platform::WindowEvent& event) {
    if (!playing(e)) {
        return false;
    }
    Play& play = *e.play;
    const renderer::TargetRect scene = e.shell->sceneRect();
    if (const auto* key = std::get_if<platform::KeyEvent>(&event.payload)) {
        // These work at any time.
        const bool ours = key->key == platform::KeyCode::F4 || key->key == platform::KeyCode::F5 ||
                          key->key == platform::KeyCode::F6;
        if (!play.focused || (ours && key->pressed)) {
            return false;
        }
        if (key->key == platform::KeyCode::Escape && key->pressed) {
            setFocused(e, false);
            return true;
        }
        play.session->pushEvent(event);
        return true;
    }
    if (const auto* move = std::get_if<platform::MouseMoveEvent>(&event.payload)) {
        play.session->pushEvent(
            {.timestampNs = event.timestampNs,
             .payload = platform::MouseMoveEvent{move->x - scene.x, move->y - scene.y}});
        return false; // The panels see it too.
    }
    if (const auto* button = std::get_if<platform::MouseButtonEvent>(&event.payload)) {
        if (button->pressed) {
            setFocused(e, !e.shell->overPanel());
        }
        if (play.focused) {
            play.session->pushEvent(event);
        }
        return play.focused && button->pressed;
    }
    const bool input = std::holds_alternative<platform::ScrollEvent>(event.payload) ||
                       std::holds_alternative<platform::TextInputEvent>(event.payload);
    if (input && play.focused) {
        play.session->pushEvent(event);
        return true;
    }
    if (std::holds_alternative<platform::FocusEvent>(event.payload)) {
        play.session->pushEvent(event);
    }
    return false;
}

Result<renderer::FrameDesc> buildPlayFrame(Editor& e, std::uint64_t sinceLast) {
    Play& play = *e.play;
    auto frame = play.session->buildFrame(e.builder, e.assets, *e.renderer, sinceLast);
    if (!frame) {
        return frame;
    }
    play.camera = frame->camera;
    play.interface =
        play.session->buildUi(e.shell->sceneRect().extent, e.window->contentScale()).has_value();
    return frame;
}

} // namespace kagami::editor
