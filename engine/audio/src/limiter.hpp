// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "spatial.hpp"

#include <algorithm>
#include <cmath>

namespace kagami::audio {

/// Keeps the output at or below -0.2 dBFS. It delays the signal by one block, so the gain is down
/// before a peak arrives.
class Limiter {
public:
    void process(const StereoBlock& in, StereoBlock& out) noexcept {
        float peak = 0.0F;
        for (const Channel& channel : in) {
            for (const float sample : channel.samples) {
                peak = std::max(peak, std::abs(sample));
            }
        }
        const float allowed = peak > kCeiling ? kCeiling / peak : 1.0F;
        // Both ends of the ramp are at most what the delayed block allows, so all of it is.
        const float recovered = gain_ + ((1.0F - gain_) * kRelease);
        const float end = std::min({allowed, delayedAllowed_, recovered});
        for (std::uint32_t ear = 0; ear < 2; ++ear) {
            for (std::uint32_t i = 0; i < kBlockFrames; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(kBlockFrames);
                out.at(ear).samples.at(i) =
                    delayed_.at(ear).samples.at(i) * (gain_ + ((end - gain_) * t));
            }
        }
        delayed_ = in;
        delayedAllowed_ = allowed;
        gain_ = end;
    }

private:
    static constexpr float kCeiling = 0.977F; ///< Just below -0.2 dBFS (0.97724).
    static constexpr float kRelease = 0.05F;  ///< Per block: about 100 ms.

    StereoBlock delayed_;
    float delayedAllowed_ = 1.0F;
    float gain_ = 1.0F;
};

} // namespace kagami::audio
