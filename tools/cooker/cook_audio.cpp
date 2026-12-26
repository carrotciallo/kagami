// SPDX-License-Identifier: Apache-2.0
#include "cook_audio.hpp"

#include <dr_wav.h>
#include <opus.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <numbers>
#include <vector>

namespace kagami::cooker {
namespace {

using audio::kOpusPacketFrames;
using audio::kSampleRate;

struct Samples {
    std::uint32_t rate = 0;
    std::uint32_t channels = 0;
    std::vector<float> interleaved;

    [[nodiscard]] std::size_t frames() const { return interleaved.size() / channels; }
};

[[nodiscard]] Result<Samples> readWav(std::span<const std::byte> bytes) {
    drwav wav;
    if (drwav_init_memory(&wav, bytes.data(), bytes.size(), nullptr) == DRWAV_FALSE) {
        return makeError(ErrorCode::InvalidArgument, "not a WAV file that dr_wav reads");
    }
    const std::unique_ptr<drwav, decltype(&drwav_uninit)> guard(&wav, drwav_uninit);
    if (wav.channels < 1 || wav.channels > 2 || wav.sampleRate < 8000 || wav.sampleRate > 192000 ||
        wav.totalPCMFrameCount == 0) {
        return makeError(ErrorCode::Unsupported,
                         std::format("{} frames of {} channels at {} Hz: one or two channels at 8 "
                                     "to 192 kHz are supported",
                                     wav.totalPCMFrameCount, wav.channels, wav.sampleRate));
    }
    Samples samples{.rate = wav.sampleRate, .channels = wav.channels};
    // A frame takes at least a bit of the file, so a forged count cannot ask for much memory.
    if (wav.totalPCMFrameCount > bytes.size() * 8) {
        return makeError(ErrorCode::InvalidArgument,
                         "the WAV header claims more than the file has");
    }
    samples.interleaved.resize(wav.totalPCMFrameCount * wav.channels);
    if (drwav_read_pcm_frames_f32(&wav, wav.totalPCMFrameCount, samples.interleaved.data()) !=
        wav.totalPCMFrameCount) {
        return makeError(ErrorCode::InvalidArgument, "the WAV file is truncated");
    }
    if (!std::ranges::all_of(samples.interleaved, [](float s) { return std::isfinite(s); })) {
        return makeError(ErrorCode::InvalidArgument,
                         "the WAV file has samples that are not finite");
    }
    return samples;
}

/// Convolves with a windowed sinc of 32 zero crossings per side, below both Nyquist frequencies.
[[nodiscard]] Samples resample(const Samples& in, std::uint32_t rate) {
    constexpr double kCrossings = 32.0;
    const double step = static_cast<double>(in.rate) / rate;
    const double cutoff = 0.97 * std::min(1.0, 1.0 / step);
    const double radius = kCrossings / cutoff;
    const auto inFrames = static_cast<std::ptrdiff_t>(in.frames());
    const auto outFrames =
        static_cast<std::size_t>(std::llround(static_cast<double>(inFrames) / step));
    Samples out{.rate = rate, .channels = in.channels};
    out.interleaved.resize(std::max<std::size_t>(outFrames, 1) * in.channels);
    for (std::size_t frame = 0; frame < out.frames(); ++frame) {
        const double center = static_cast<double>(frame) * step;
        const auto first = static_cast<std::ptrdiff_t>(std::ceil(center - radius));
        const auto last = static_cast<std::ptrdiff_t>(std::floor(center + radius));
        std::array<double, 2> sums{};
        double total = 0.0;
        for (std::ptrdiff_t i = first; i <= last; ++i) {
            const double x = (static_cast<double>(i) - center) * std::numbers::pi;
            const double sinc = std::abs(x) < 1.0e-9 ? 1.0 : std::sin(x * cutoff) / (x * cutoff);
            const double w = x / radius; // Blackman
            const double weight = sinc * (0.42 + (0.5 * std::cos(w)) + (0.08 * std::cos(2.0 * w)));
            total += weight;
            if (i < 0 || i >= inFrames) {
                continue;
            }
            for (std::uint32_t c = 0; c < in.channels; ++c) {
                sums.at(c) +=
                    weight * in.interleaved[(static_cast<std::size_t>(i) * in.channels) + c];
            }
        }
        for (std::uint32_t c = 0; c < in.channels; ++c) {
            out.interleaved[(frame * in.channels) + c] = static_cast<float>(sums.at(c) / total);
        }
    }
    return out;
}

[[nodiscard]] audio::PcmSamples encodePcm(const Samples& in) {
    audio::PcmSamples samples(in.interleaved.size());
    std::ranges::transform(in.interleaved, samples.begin(), [](float s) {
        const float clamped = std::clamp(s, -1.0F, 1.0F);
        return static_cast<std::int16_t>(
            std::clamp(std::lround(clamped * 32768.0F), -32768L, 32767L));
    });
    return samples;
}

[[nodiscard]] Result<audio::OpusPackets> encodeOpus(const Samples& in) {
    const auto failed = [](int error) {
        return makeError(ErrorCode::Internal, std::format("Opus: {}", opus_strerror(error)));
    };
    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(static_cast<opus_int32>(kSampleRate), static_cast<int>(in.channels),
                            OPUS_APPLICATION_AUDIO, &error),
        opus_encoder_destroy);
    if (error != OPUS_OK) {
        return failed(error);
    }
    opus_int32 lookahead = 0;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): the interface of Opus
    opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(static_cast<opus_int32>(64000 * in.channels)));
    opus_encoder_ctl(encoder.get(), OPUS_GET_LOOKAHEAD(&lookahead));
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    audio::OpusPackets out{.preSkip = static_cast<std::uint32_t>(lookahead)};
    const std::size_t frames = in.frames() + out.preSkip;
    std::vector<float> block(std::size_t{kOpusPacketFrames} * in.channels);
    std::array<unsigned char, 4000> packet{}; // the size that Opus recommends
    for (std::size_t frame = 0; frame < frames; frame += kOpusPacketFrames) {
        std::ranges::fill(block, 0.0F);
        const std::size_t begin = std::min(frame * in.channels, in.interleaved.size());
        const std::size_t count = std::min(block.size(), in.interleaved.size() - begin);
        std::ranges::copy(std::span(in.interleaved).subspan(begin, count), block.begin());
        const opus_int32 size =
            opus_encode_float(encoder.get(), block.data(), static_cast<int>(kOpusPacketFrames),
                              packet.data(), static_cast<opus_int32>(packet.size()));
        if (size < 0) {
            return failed(size);
        }
        const std::span bytes =
            std::as_bytes(std::span(packet)).first(static_cast<std::size_t>(size));
        out.bytes.insert(out.bytes.end(), bytes.begin(), bytes.end());
        out.ends.push_back(static_cast<std::uint32_t>(out.bytes.size()));
    }
    return out;
}

} // namespace

Result<audio::Sound> cookAudio(std::span<const std::byte> wav, SoundFormat format) {
    auto samples = readWav(wav);
    if (!samples) {
        return std::unexpected(samples.error());
    }
    if (samples->rate != kSampleRate) {
        *samples = resample(*samples, kSampleRate);
    }
    audio::Sound sound{.channels = samples->channels, .frames = samples->frames()};
    const bool isLong = sound.frames > std::uint64_t{10} * kSampleRate;
    if (format == SoundFormat::Opus || (format == SoundFormat::Auto && isLong)) {
        auto packets = encodeOpus(*samples);
        if (!packets) {
            return std::unexpected(packets.error());
        }
        sound.data = std::move(*packets);
    } else {
        sound.data = encodePcm(*samples);
    }
    if (auto valid = audio::validate(sound); !valid) {
        return std::unexpected(valid.error());
    }
    return sound;
}

} // namespace kagami::cooker
