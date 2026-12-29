// SPDX-License-Identifier: Apache-2.0
// What the document panel and the play world show of each other (RFC 0006 §4 ED6): the state of an
// animation graph, and a sequence as its text is now, alone in a play world without scripts.
#include "cook_timeline.hpp"
#include "editor.hpp"

#include <kagami/core/json.hpp>

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::editor {
namespace {

/// The document whose sequence the user edits, or null.
[[nodiscard]] const SourceDocument* sequenceOf(const Editor& e) {
    const SourceDocument* open = e.documents.shown();
    return open != nullptr && open->kind() == "sequence" && !open->isMeta() ? open : nullptr;
}

/// The state that the graph of the document panel is in: on the selected entity if that plays it,
/// or else on the first one that does.
[[nodiscard]] std::optional<std::size_t> stateOf(const Editor& e) {
    const SourceDocument* open = e.documents.shown();
    if (!e.play || open == nullptr || open->kind() != "animgraph") {
        return std::nullopt;
    }
    const runtime::Registry& world = e.play->session->world().registry();
    std::optional<std::size_t> found;
    world.each<const runtime::AnimationGraph>(
        [&](runtime::Entity entity, const runtime::AnimationGraph& graph) {
            const bool selected = std::ranges::contains(e.shell->selection(), entity);
            if (graph.graph == open->asset() && graph.layers > 0 && (!found || selected)) {
                found = graph.states.at(graph.layers - 1);
            }
        });
    return found;
}

/// Gives the library the sequence as it is in the document.
[[nodiscard]] Result<void> bring(Editor& e, const SourceDocument& open) {
    return json::read(open.document().text())
        .and_then(
            [](const auto& doc) { return cooker::parseTimeline(yyjson_doc_get_root(doc.get())); })
        .transform([&](runtime::Timeline timeline) {
            e.library->editTimeline(open.asset(), std::move(timeline));
        });
}

[[nodiscard]] Result<void> begin(Editor& e, const Guid& sequence) {
    runtime::Registry scene = e.world.registry();
    const std::vector<runtime::Entity> all{scene.entities().begin(), scene.entities().end()};
    for (const runtime::Entity entity : all) {
        scene.remove<runtime::Script>(entity);
        scene.remove<runtime::Sequence>(entity);
    }
    const runtime::Entity director = scene.create();
    runtime::Name name;
    std::ranges::copy(std::string_view("sequence"), name.value.begin());
    scene.set(director, name);
    scene.set(director, runtime::Sequence{.asset = sequence, .speed = 0.0F});
    if (auto started = startPlay(e, {}, std::move(scene)); !started) {
        return started;
    }
    e.play->sequence = sequence;
    e.play->director = director;
    return {};
}

/// Shows the scene at `time`, and goes on from there with `run`.
[[nodiscard]] Result<void> seek(Editor& e, double time, bool run) {
    Play& play = *e.play;
    const runtime::Timeline* timeline = e.library->findTimeline(play.sequence);
    // At its end a sequence is over, and its last shot too.
    constexpr double kBeforeEnd = 0.001;
    const double last = static_cast<double>(timeline->duration) - kBeforeEnd;
    return play.session->world()
        .apply(runtime::SetSequence{.entity = play.director,
                                    .sequence = {.asset = play.sequence,
                                                 .time = std::clamp(time, 0.0, last),
                                                 .speed = run ? 1.0F : 0.0F}})
        .and_then([&](const auto&) { return play.session->stepTick({}); })
        .transform([&] {
            pausePlay(e, !run);
            e.shell->documents().showTime(time, run);
        });
}

} // namespace

void perform(Editor& e, const Rehearse& request) {
    const SourceDocument* open = sequenceOf(e);
    if (open == nullptr || !e.file || e.library == nullptr) {
        return;
    }
    if (e.play && e.play->sequence != open->asset()) {
        stopPlay(e);
    }
    const auto shown =
        bring(e, *open)
            .and_then([&] { return e.play ? Result<void>{} : begin(e, open->asset()); })
            .and_then([&] { return seek(e, request.time, request.run); });
    if (!shown) {
        refuse(e, shown.error());
    }
}

void showInPanel(Editor& e) {
    e.shell->documents().showState(stateOf(e));
    if (!e.play || e.play->sequence.isNull() || !playing(e)) {
        return;
    }
    const auto& world = e.play->session->world().registry();
    const auto* sequence = world.get<runtime::Sequence>(e.play->director);
    const bool over = sequence->playing == 0;
    if (over) {
        pausePlay(e, true);
    }
    e.shell->documents().showTime(sequence->time, !over);
}

void rehearseAgain(Editor& e) {
    const SourceDocument* open = sequenceOf(e);
    if (open == nullptr || !e.play || e.play->sequence != open->asset() ||
        !open->document().problem().empty()) {
        return;
    }
    const auto* sequence =
        e.play->session->world().registry().get<runtime::Sequence>(e.play->director);
    if (sequence != nullptr) {
        perform(e, Rehearse{.time = sequence->time, .run = playing(e)});
    }
}

} // namespace kagami::editor
