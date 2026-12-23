// SPDX-License-Identifier: Apache-2.0
#include "sound.hpp"

#include <kagami/platform/system.hpp>

#include <cstddef>
#include <span>
#include <utility>
#include <vector>

namespace kagami::mirror0 {

Sound::Sound(runtime::AudioPlayer loaded)
    : player(std::move(loaded)),
      output({}, [this](std::span<float> interleaved) { player.render(interleaved); }) {}

Result<std::unique_ptr<Sound>> openSound(JobSystem& jobs) {
    return platform::readFile(KAGAMI_DEFAULT_HRTF)
        .and_then([&jobs](const std::vector<std::byte>& hrtf) {
            return runtime::AudioPlayer::create(hrtf, &jobs);
        })
        .transform([](runtime::AudioPlayer&& player) {
            return std::make_unique<Sound>(std::move(player));
        });
}

} // namespace kagami::mirror0
