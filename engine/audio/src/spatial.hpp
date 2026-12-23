// SPDX-License-Identifier: Apache-2.0
#pragma once

// The part of the mixer built on Steam Audio (docs/audio.md §2): HRTF, band equalizer and
// convolution. Objects are created on the control side; process() runs on the audio thread and
// neither allocates nor locks.

#include <kagami/audio/mixer.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <array>
#include <cstddef>
#include <memory>
#include <span>

namespace kagami::audio {

/// One block of one channel, aligned for SIMD.
struct alignas(64) Channel {
    std::array<float, kBlockFrames> samples{};
};
using StereoBlock = std::array<Channel, 2>;

/// A set of head-related transfer functions (.khrtf).
class Hrtf {
public:
    [[nodiscard]] static Result<Hrtf> load(std::span<const std::byte> bytes);
    ~Hrtf();
    Hrtf(Hrtf&&) noexcept;
    Hrtf& operator=(Hrtf&&) noexcept;
    Hrtf(const Hrtf&) = delete;
    Hrtf& operator=(const Hrtf&) = delete;

private:
    friend class SpatialFilter;
    struct Data;
    explicit Hrtf(std::unique_ptr<Data> data) noexcept;
    std::unique_ptr<Data> data_;
};

/// The filters of one voice: band gains, then the HRTF of a direction.
class SpatialFilter {
public:
    explicit SpatialFilter(const Hrtf& hrtf);
    ~SpatialFilter();
    SpatialFilter(SpatialFilter&&) noexcept;
    SpatialFilter& operator=(SpatialFilter&&) noexcept;
    SpatialFilter(const SpatialFilter&) = delete;
    SpatialFilter& operator=(const SpatialFilter&) = delete;

    /// Forgets the previous voice.
    void reset() noexcept;
    /// `bandGains` lie in [1/16, 1], which the filters can do. `direction` is a unit vector in the
    /// listener's frame (+X right, +Y up, -Z forward). `hrtf` is the one of the constructor; its
    /// lookups share scratch memory, so one thread uses it.
    void process(Hrtf& hrtf, const std::array<float, kBands>& bandGains, const Vec3& direction,
                 Channel& in, StereoBlock& out) noexcept;

private:
    struct Data;
    std::unique_ptr<Data> data_;
};

/// Convolution of the reverb bus with a stereo impulse response.
class Convolver {
public:
    Convolver();
    ~Convolver();
    Convolver(Convolver&&) noexcept;
    Convolver& operator=(Convolver&&) noexcept;
    Convolver(const Convolver&) = delete;
    Convolver& operator=(const Convolver&) = delete;

    /// Control side: the response from the next block on, cut to kMaxReverbFrames. False while the
    /// audio thread has not taken the previous one; try again later.
    [[nodiscard]] bool setResponse(std::span<const float> left, std::span<const float> right);
    /// Audio thread.
    void process(Channel& in, StereoBlock& out) noexcept;

private:
    struct Data;
    std::unique_ptr<Data> data_;
};

} // namespace kagami::audio
