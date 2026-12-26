// SPDX-License-Identifier: Apache-2.0
#include "sound_reader.hpp"

#include <kagami/core/assert.hpp>

#include <opus.h>

#include <algorithm>
#include <utility>

namespace kagami::audio {
namespace {

/// Packets before a start in the middle until the decoder has settled (80 ms, RFC 7845 §4.6).
constexpr std::uint32_t kPreRollPackets = 4;
constexpr std::size_t kCapacity = std::size_t{SoundReader::kMaxPeek} + kOpusPacketFrames;

} // namespace

SoundReader::SoundReader()
    : buffer_(kCapacity * 2),
      decoder_((static_cast<std::size_t>(opus_decoder_get_size(2)) / sizeof(std::max_align_t)) +
               1) {}

OpusDecoder* SoundReader::decoder() noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): opus_decoder_init() made it here
    return reinterpret_cast<OpusDecoder*>(decoder_.data());
}

void SoundReader::start(const Sound& sound, std::uint64_t frame, bool loop) noexcept {
    sound_ = &sound;
    loop_ = loop;
    current_ = frame;
    next_ = frame;
    size_ = 1; // the frame before
    skip_ = 0;
    std::ranges::fill(std::span(buffer_).first(2), 0.0F);
    if (const auto* opus = std::get_if<OpusPackets>(&sound.data)) {
        const std::uint64_t decoded = opus->preSkip + frame;
        const auto packet = static_cast<std::uint32_t>(decoded / kOpusPacketFrames);
        packet_ = packet > kPreRollPackets ? packet - kPreRollPackets : 0;
        skip_ = static_cast<std::uint32_t>(decoded - (std::uint64_t{packet_} * kOpusPacketFrames));
        const int error = opus_decoder_init(decoder(), static_cast<opus_int32>(kSampleRate),
                                            static_cast<int>(sound.channels));
        KAGAMI_ASSERT(error == OPUS_OK, "a valid Opus configuration");
    }
}

void SoundReader::decode(const OpusPackets& opus) noexcept {
    const std::span<float> out = std::span(buffer_).subspan(
        std::size_t{size_} * sound_->channels, std::size_t{kOpusPacketFrames} * sound_->channels);
    bool decoded = false;
    if (packet_ < opus.ends.size()) {
        const std::uint32_t begin = packet_ == 0 ? 0 : opus.ends[packet_ - 1];
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes of the C interface
        const auto* packet = reinterpret_cast<const unsigned char*>(&opus.bytes[begin]);
        const int frames = opus_decode_float(decoder(), packet,
                                             static_cast<opus_int32>(opus.ends[packet_] - begin),
                                             out.data(), static_cast<int>(kOpusPacketFrames), 0);
        decoded = std::cmp_equal(frames, kOpusPacketFrames);
    }
    if (!decoded) { // damaged
        std::ranges::fill(out, 0.0F);
    }
    ++packet_;
}

bool SoundReader::prepare() noexcept {
    if (skip_ < kOpusPacketFrames) {
        return true;
    }
    if (const auto* opus = std::get_if<OpusPackets>(&sound_->data)) {
        decode(*opus);
    }
    skip_ -= kOpusPacketFrames;
    return false;
}

void SoundReader::append(std::uint32_t wanted) noexcept {
    const std::uint32_t channels = sound_->channels;
    const std::span<float> free = std::span(buffer_).subspan(std::size_t{size_} * channels);
    const std::uint64_t left = sound_->frames - next_;
    if (left == 0) {
        std::ranges::fill(free.first(std::size_t{wanted} * channels), 0.0F);
        size_ += wanted;
        return;
    }
    std::uint32_t count = 0;
    if (const auto* opus = std::get_if<OpusPackets>(&sound_->data)) {
        decode(*opus);
        if (skip_ > 0) {
            const std::span<const float> kept =
                free.first(std::size_t{kOpusPacketFrames} * channels)
                    .subspan(std::size_t{skip_} * channels);
            std::ranges::copy(kept, free.begin());
        }
        count =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(left, kOpusPacketFrames - skip_));
        skip_ = 0;
    } else if (const auto* pcm = std::get_if<PcmSamples>(&sound_->data)) {
        count = static_cast<std::uint32_t>(std::min<std::uint64_t>(left, wanted));
        const std::span<const std::int16_t> samples = std::span(*pcm).subspan(next_ * channels);
        std::ranges::transform(samples.first(std::size_t{count} * channels), free.begin(),
                               [](std::int16_t s) { return static_cast<float>(s) / 32768.0F; });
    }
    size_ += count;
    next_ += count;
    if (loop_ && next_ == sound_->frames) {
        next_ = 0;
        if (const auto* opus = std::get_if<OpusPackets>(&sound_->data)) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the interface of Opus
            opus_decoder_ctl(decoder(), OPUS_RESET_STATE);
            packet_ = 0;
            skip_ = opus->preSkip;
        }
    }
}

std::span<const float> SoundReader::peek(std::uint32_t count) noexcept {
    KAGAMI_ASSERT(count <= kMaxPeek, "a peek beyond the buffer");
    while (size_ < count) {
        append(count - size_);
    }
    return std::span(buffer_).first(std::size_t{count} * sound_->channels);
}

void SoundReader::advance(std::uint32_t frames) noexcept {
    if (frames == 0) {
        return;
    }
    const std::span<float> kept = std::span(buffer_)
                                      .first(std::size_t{size_} * sound_->channels)
                                      .subspan(std::size_t{frames} * sound_->channels);
    std::ranges::copy(kept, buffer_.begin());
    size_ -= frames;
    current_ += frames;
}

} // namespace kagami::audio
