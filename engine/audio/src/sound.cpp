// SPDX-License-Identifier: Apache-2.0
#include <kagami/audio/sound.hpp>
#include <kagami/core/binary_io.hpp>

#include <opus.h>

#include <algorithm>
#include <cstring>
#include <string>

namespace kagami::audio {
namespace {

constexpr std::uint32_t kMagic = 0x4455414B; // "KAUD"
constexpr std::uint32_t kVersion = 1;
constexpr std::uint32_t kPcm = 0;
constexpr std::uint32_t kOpus = 1;

[[nodiscard]] std::unexpected<Error> invalid(const char* what) {
    return makeError(ErrorCode::InvalidArgument, std::string("sound: ") + what);
}

[[nodiscard]] Result<void> validatePackets(const OpusPackets& opus, std::uint64_t frames) {
    std::uint32_t begin = 0;
    for (const std::uint32_t end : opus.ends) {
        if (end <= begin || end > opus.bytes.size()) {
            return invalid("packet offsets out of order");
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes of the C interface
        const auto* packet = reinterpret_cast<const unsigned char*>(&opus.bytes[begin]);
        if (opus_packet_get_nb_samples(packet, static_cast<opus_int32>(end - begin),
                                       static_cast<opus_int32>(kSampleRate)) !=
            static_cast<int>(kOpusPacketFrames)) {
            return invalid("an Opus packet of another length");
        }
        begin = end;
    }
    if (begin != opus.bytes.size() || opus.preSkip >= kOpusPacketFrames ||
        std::uint64_t{opus.ends.size()} * kOpusPacketFrames < opus.preSkip + frames) {
        return invalid("Opus packets do not match the length");
    }
    return {};
}

} // namespace

Result<void> validate(const Sound& sound) {
    constexpr std::uint64_t kMaxFrames = std::uint64_t{1} << 32U; // a day
    if (sound.channels < 1 || sound.channels > 2 || sound.frames == 0 ||
        sound.frames > kMaxFrames) {
        return invalid("one or two channels and at least one frame");
    }
    if (const auto* opus = std::get_if<OpusPackets>(&sound.data)) {
        return validatePackets(*opus, sound.frames);
    }
    if (std::get<PcmSamples>(sound.data).size() != sound.frames * sound.channels) {
        return invalid("samples do not match the length");
    }
    return {};
}

std::vector<std::byte> writeSound(const Sound& sound) {
    BinaryWriter out;
    out.u32(kMagic);
    out.u32(kVersion);
    out.u32(std::holds_alternative<PcmSamples>(sound.data) ? kPcm : kOpus);
    out.u32(sound.channels);
    out.u64(sound.frames);
    if (const auto* opus = std::get_if<OpusPackets>(&sound.data)) {
        out.u32(opus->preSkip);
        out.u32(static_cast<std::uint32_t>(opus->ends.size()));
        out.bytes(std::as_bytes(std::span(opus->ends)));
        out.bytes(opus->bytes);
    } else {
        out.bytes(std::as_bytes(std::span(std::get<PcmSamples>(sound.data))));
    }
    return out.take();
}

Result<Sound> readSound(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    if (in.u32() != kMagic || in.u32() != kVersion) {
        return invalid("not a .kaudio of this version");
    }
    const std::uint32_t encoding = in.u32();
    Sound sound;
    sound.channels = in.u32();
    sound.frames = in.u64();
    if (encoding == kOpus) {
        OpusPackets opus{.preSkip = in.u32()};
        const std::size_t packets = in.u32();
        const std::span<const std::byte> ends = in.bytes(packets * sizeof(std::uint32_t));
        if (!in.ok()) {
            return invalid("truncated");
        }
        opus.ends.resize(packets);
        std::ranges::copy(ends, std::as_writable_bytes(std::span(opus.ends)).begin());
        const std::span<const std::byte> data = in.bytes(in.remaining());
        opus.bytes.assign(data.begin(), data.end());
        sound.data = std::move(opus);
    } else if (encoding == kPcm) {
        const std::span<const std::byte> data = in.bytes(in.remaining());
        PcmSamples samples(data.size() / sizeof(std::int16_t));
        std::ranges::copy(data.first(samples.size() * sizeof(std::int16_t)),
                          std::as_writable_bytes(std::span(samples)).begin());
        sound.data = std::move(samples);
    } else {
        return invalid("unknown encoding");
    }
    if (auto valid = validate(sound); !valid) {
        return std::unexpected(valid.error());
    }
    return sound;
}

} // namespace kagami::audio
