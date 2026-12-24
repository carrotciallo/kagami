// SPDX-License-Identifier: Apache-2.0
#include "soundtrack.hpp"

#include "validation.hpp"

#include <algorithm>
#include <utility>

namespace kagami::runtime {

Result<void> changeMusic(Music& music, const SetMusic& change, std::uint64_t tick) {
    if (!validMusicState(change.state)) {
        return makeError(ErrorCode::InvalidArgument,
                         "a state of music has a name of at most 63 bytes");
    }
    decltype(Music::state) state{};
    std::ranges::copy(change.state, state.begin());
    if (change.asset.isNull()) {
        music = {};
    } else if (change.asset != music.asset) {
        music = {.asset = change.asset,
                 .state = state,
                 .previousState = state,
                 .startTick = tick,
                 .changeTick = tick};
    } else if (state != music.state) {
        music.previousState = std::exchange(music.state, state);
        music.changeTick = tick;
    }
    return {};
}

void startMusic(Music& music, const Music& playing, std::uint64_t tick) {
    const SetMusic wanted{.asset = music.asset, .state = std::string(textOf(music.state))};
    music = playing;
    const bool changed = changeMusic(music, wanted, tick).has_value();
    KAGAMI_ASSERT(changed, "a string64 holds the name of a state");
}

} // namespace kagami::runtime
