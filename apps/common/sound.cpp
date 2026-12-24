// SPDX-License-Identifier: Apache-2.0
#include "sound.hpp"

#include <kagami/platform/system.hpp>

#include <cstddef>
#include <span>
#include <utility>
#include <vector>

namespace kagami::app {

Sound::Sound(runtime::AudioPlayer loaded)
    : player(std::move(loaded)),
      output({}, [this](std::span<float> interleaved) { player.render(interleaved); }) {}

Result<std::unique_ptr<Sound>> openSound(JobSystem& jobs, const std::filesystem::path& hrtf) {
    return platform::readFile(hrtf)
        .and_then([&jobs](const std::vector<std::byte>& bytes) {
            return runtime::AudioPlayer::create(bytes, &jobs);
        })
        .transform([](runtime::AudioPlayer&& player) {
            return std::make_unique<Sound>(std::move(player));
        });
}

} // namespace kagami::app
