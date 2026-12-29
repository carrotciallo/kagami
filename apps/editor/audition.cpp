// SPDX-License-Identifier: Apache-2.0
// Sounds, sound cues and music by themselves (RFC 0006 §4 ED6), through the player of the game: a
// cue picks another variant each time, and music changes its state at the next bar.
#include "editor.hpp"
#include "json_text.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <string>
#include <utility>

namespace kagami::editor {
namespace {

constexpr std::uint64_t kTick = 1'000'000'000 / 60;

[[nodiscard]] const SourceDocument* soundOf(const Editor& e) {
    const SourceDocument* open = e.documents.shown();
    const auto is = [&](std::string_view kind) { return open->kind() == kind; };
    return open != nullptr && (is("sound") || is("sound_cue") || is("music")) ? open : nullptr;
}

/// The state of the music that is selected, or none.
[[nodiscard]] std::string stateOf(const Editor& e, const SourceDocument& open) {
    const auto name = jsonAt(open.document().text(), e.shell->documents().place() + "/name");
    return fromJsonString(name.value_or("")).value_or("");
}

[[nodiscard]] Result<std::unique_ptr<Audition>> begin(Editor& e, const SourceDocument& open) {
    auto sound = app::openSound(*e.jobs, KAGAMI_DEFAULT_HRTF);
    if (!sound) {
        return std::unexpected(sound.error());
    }
    runtime::Registry scene;
    const runtime::Entity speaker = scene.create();
    auto world = runtime::World::create(std::move(scene), e.jobs.get(), e.library.get());
    if (!world) {
        return std::unexpected(world.error());
    }
    const std::uint64_t now = platform::monotonicNanoseconds();
    if (open.kind() != "music") {
        // The tick in which a cue starts decides what it picks.
        constexpr std::uint64_t kStarts = 32;
        for (std::uint64_t i = 0; i < now % kStarts; ++i) {
            world->tick();
        }
        const auto played = world->apply(runtime::SetAudioSource{
            .entity = speaker,
            .source = {.sound = open.asset(), .spatial = 0, .playback = runtime::Playback::Once}});
        if (!played) {
            return std::unexpected(played.error());
        }
    }
    return std::make_unique<Audition>(Audition{.asset = open.asset(),
                                               .world = std::move(*world),
                                               .sound = std::move(*sound),
                                               .last = now,
                                               .heard = now});
}

/// The music goes on in the state that the user selects.
void chooseState(const Editor& e, const SourceDocument& open, Audition& audition) {
    std::string state = stateOf(e, open);
    const bool plays = !audition.world.registry().resource<runtime::Music>().asset.isNull();
    if (plays && (state.empty() || state == audition.state)) {
        return;
    }
    audition.state = state;
    if (const auto set = audition.world.apply(
            runtime::SetMusic{.asset = audition.asset, .state = std::move(state)});
        !set) {
        logWarn("editor: {}", set.error().message); // A state that is not saved yet.
    }
}

/// False once it is over.
[[nodiscard]] bool goOn(const Editor& e, const SourceDocument& open, Audition& audition,
                        std::uint64_t now) {
    const std::uint64_t elapsed = now - audition.last;
    if (elapsed < kTick) {
        return true;
    }
    if (open.kind() == "music") {
        chooseState(e, open, audition);
    }
    constexpr std::uint64_t kMost = 8; // After a pause of the editor.
    for (std::uint64_t i = 0; i < std::min(elapsed / kTick, kMost); ++i) {
        audition.world.tick();
    }
    audition.last = now - (elapsed % kTick);
    audition.sound->player.update(audition.world, e.assets, {}, elapsed);
    if (!audition.sound->player.audible().empty()) {
        audition.heard = now;
    }
    constexpr std::uint64_t kSilence = 500'000'000;
    return now - audition.heard < kSilence;
}

} // namespace

void followAudition(Editor& e, std::uint64_t now) {
    if (e.audition) {
        const SourceDocument* open = soundOf(e);
        const bool shown = open != nullptr && open->asset() == e.audition->asset && !e.play;
        if (!shown || !goOn(e, *open, *e.audition, now)) {
            e.audition.reset();
        }
    }
    e.shell->documents().showListening(e.audition != nullptr);
}

void perform(Editor& e, const Listen& request) {
    const SourceDocument* open = soundOf(e);
    e.audition.reset();
    if (!request.play || open == nullptr || e.library == nullptr) {
        return;
    }
    auto audition = begin(e, *open);
    if (!audition) {
        refuse(e, audition.error());
        return;
    }
    e.audition = std::move(*audition);
}

} // namespace kagami::editor
