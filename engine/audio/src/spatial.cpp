// SPDX-License-Identifier: Apache-2.0
#include "spatial.hpp"

#include <kagami/core/binary_io.hpp>

#include <binaural_effect.h>
#include <context.h>
#include <eq_effect.h>
#include <error.h>
#include <hrtf_database.h>
#include <overlap_save_convolution_effect.h>
#include <polar_vector.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

namespace kagami::audio {
namespace {

constexpr int kFrame = static_cast<int>(kBlockFrames);
constexpr std::uint32_t kKhrtMagic = 0x5452484B; // "KHRT"
constexpr std::uint32_t kKhrtVersion = 1;
/// Version 3 of Steam Audio's own HRTF format: the one with Ambisonics data.
constexpr std::int32_t kPhononVersion = 3;

[[nodiscard]] const ipl::AudioSettings& settings() {
    static const ipl::AudioSettings kSettings(static_cast<int>(kSampleRate), kFrame);
    return kSettings;
}

[[nodiscard]] ipl::AudioBuffer view(Channel& channel, std::array<float*, 1>& pointers) {
    pointers = {channel.samples.data()};
    return {1, kFrame, pointers.data()};
}

[[nodiscard]] ipl::AudioBuffer view(StereoBlock& block, std::array<float*, 2>& pointers) {
    pointers = {block[0].samples.data(), block[1].samples.data()};
    return {2, kFrame, pointers.data()};
}

/// Rewrites a .khrtf in the format of ipl::HRTFMap. A .khrtf holds magic, version, sample rate, the
/// numbers of azimuths, elevations and samples (u32 each), the value of sample 32767 (f32), the
/// angles as int16 degrees in interaural polar coordinates, and int16 samples by
/// [ear][azimuth][elevation][sample].
[[nodiscard]] Result<std::vector<std::byte>> toPhonon(std::span<const std::byte> bytes) {
    const auto invalid = [](const char* what) {
        return makeError(ErrorCode::InvalidArgument, std::string("HRTF: ") + what);
    };
    BinaryReader in(bytes);
    if (in.u32() != kKhrtMagic || in.u32() != kKhrtVersion) {
        return invalid("not a .khrtf of this version");
    }
    const std::uint32_t sampleRate = in.u32();
    const std::uint32_t azimuths = in.u32();
    const std::uint32_t elevations = in.u32();
    const std::uint32_t samples = in.u32();
    const float peak = in.f32();
    if (sampleRate != kSampleRate || azimuths < 2 || azimuths > 180 || elevations < 2 ||
        elevations > 360 || samples == 0 || samples > 1024 || !std::isfinite(peak)) {
        return invalid("unsupported grid, rate or length");
    }
    const std::size_t directions = std::size_t{azimuths} * elevations;
    const std::size_t angleCount = std::size_t{azimuths} + elevations;
    std::vector<std::int16_t> values(angleCount + (directions * samples * 2));
    const std::span<const std::byte> stored = in.bytes(values.size() * sizeof(std::int16_t));
    if (!in.ok() || in.remaining() != 0) {
        return invalid("size does not match the header");
    }
    std::memcpy(values.data(), stored.data(), stored.size());
    const std::span angles = std::span(values).first(angleCount);

    BinaryWriter out;
    out.u32(kKhrtMagic); // skipped by the reader
    out.i32(kPhononVersion);
    out.i32(static_cast<std::int32_t>(directions));
    constexpr float kRadians = std::numbers::pi_v<float> / 180.0F;
    for (const std::int16_t a : angles.first(azimuths)) {
        for (const std::int16_t e : angles.subspan(azimuths)) {
            const float azimuth = static_cast<float>(a) * kRadians;
            const float elevation = static_cast<float>(e) * kRadians;
            // The azimuth turns towards +X, the elevation starts straight down and passes the
            // front.
            const ipl::SphericalVector3f polar(
                ipl::Vector3f(std::sin(azimuth), -std::cos(azimuth) * std::cos(elevation),
                              -std::cos(azimuth) * std::sin(elevation)));
            out.f32(polar.elevation / kRadians);
            out.f32(polar.azimuth / kRadians);
        }
    }
    const auto rateAndLength = [&] {
        out.i32(static_cast<std::int32_t>(sampleRate));
        out.i32(static_cast<std::int32_t>(samples));
    };
    out.i32(1);
    rateAndLength();
    for (const std::int16_t sample : std::span(values).subspan(angleCount)) {
        out.f32(static_cast<float>(sample) * peak / 32767.0F);
    }
    // Ambisonics responses of order 3 (16 channels), which nothing here decodes: zeros save
    // projecting them.
    out.i32(3);
    rateAndLength();
    for (std::size_t i = 0; i < std::size_t{16} * samples * 2; ++i) {
        out.f32(0.0F);
    }
    return out.take();
}

} // namespace

struct Hrtf::Data {
    explicit Data(const ipl::HRTFSettings& hrtf)
        : database(hrtf, settings().samplingRate, settings().frameSize) {}
    ipl::HRTFDatabase database;
};

Hrtf::Hrtf(std::unique_ptr<Data> data) noexcept : data_(std::move(data)) {}
Hrtf::~Hrtf() = default;
Hrtf::Hrtf(Hrtf&&) noexcept = default;
Hrtf& Hrtf::operator=(Hrtf&&) noexcept = default;

Result<Hrtf> Hrtf::load(std::span<const std::byte> bytes) {
    auto phonon = toPhonon(bytes);
    if (!phonon) {
        return std::unexpected(phonon.error());
    }
    ipl::HRTFSettings hrtf;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): a file as unsigned char
    hrtf.hrtfData = reinterpret_cast<const std::uint8_t*>(phonon->data());
    try {
        return Hrtf(std::make_unique<Data>(hrtf));
    } catch (const ipl::Exception&) {
        return makeError(ErrorCode::InvalidArgument, "HRTF: rejected by Steam Audio");
    }
}

struct SpatialFilter::Data {
    explicit Data(const ipl::HRTFDatabase& hrtf)
        : equalizer(settings()), binaural(settings(), ipl::BinauralEffectSettings{.hrtf = &hrtf}) {}
    ipl::EQEffect equalizer;
    ipl::BinauralEffect binaural;
    Channel equalized;
};

SpatialFilter::SpatialFilter(const Hrtf& hrtf)
    : data_(std::make_unique<Data>(hrtf.data_->database)) {}
SpatialFilter::~SpatialFilter() = default;
SpatialFilter::SpatialFilter(SpatialFilter&&) noexcept = default;
SpatialFilter& SpatialFilter::operator=(SpatialFilter&&) noexcept = default;

void SpatialFilter::reset() noexcept {
    data_->equalizer.reset();
    data_->binaural.reset();
}

void SpatialFilter::process(Hrtf& hrtf, const std::array<float, kBands>& bandGains,
                            const Vec3& direction, Channel& in, StereoBlock& out) noexcept {
    std::array<float*, 1> inPointers{};
    std::array<float*, 1> equalizedPointers{};
    std::array<float*, 2> outPointers{};
    const ipl::AudioBuffer input = view(in, inPointers);
    ipl::AudioBuffer equalized = view(data_->equalized, equalizedPointers);
    ipl::AudioBuffer output = view(out, outPointers);
    data_->equalizer.apply(ipl::EQEffectParams{.gains = bandGains.data()}, input, equalized);
    const ipl::Vector3f towards(direction.x, direction.y, direction.z);
    data_->binaural.apply({.direction = &towards,
                           .interpolation = ipl::HRTFInterpolation::Bilinear,
                           .hrtf = &hrtf.data_->database},
                          equalized, output);
}

struct Convolver::Data {
    static constexpr int kSamples = static_cast<int>(kMaxReverbFrames);
    // The partitioner leaves samples of the block before in a partial last one.
    static_assert(kMaxReverbFrames % kBlockFrames == 0);
    ipl::OverlapSaveConvolutionEffect effect{settings(), {2, kSamples}};
    ipl::OverlapSavePartitioner partitioner{kFrame};
    /// Of first order, which has four channels; two are used.
    ipl::ImpulseResponse response{static_cast<float>(kMaxReverbFrames) /
                                      static_cast<float>(kSampleRate),
                                  1, static_cast<int>(kSampleRate)};
    ipl::OverlapSaveFIR next{2, kSamples, kFrame};
    /// Whether `next` holds a response for the audio thread, which owns it until it clears this.
    std::atomic<bool> ready = false;
};

Convolver::Convolver() : data_(std::make_unique<Data>()) {}
Convolver::~Convolver() = default;
Convolver::Convolver(Convolver&&) noexcept = default;
Convolver& Convolver::operator=(Convolver&&) noexcept = default;

bool Convolver::setResponse(std::span<const float> left, std::span<const float> right) {
    Data& d = *data_;
    if (d.ready.load(std::memory_order_acquire)) {
        return false;
    }
    d.response.reset();
    const std::size_t capacity = kMaxReverbFrames;
    std::ranges::copy(left.first(std::min(left.size(), capacity)), d.response[0]);
    std::ranges::copy(right.first(std::min(right.size(), capacity)), d.response[1]);
    d.partitioner.partition(d.response, 2, Data::kSamples, d.next);
    d.ready.store(true, std::memory_order_release);
    return true;
}

void Convolver::process(Channel& in, StereoBlock& out) noexcept {
    Data& d = *data_;
    const bool updated = d.ready.load(std::memory_order_acquire);
    std::array<float*, 1> inPointers{};
    std::array<float*, 2> outPointers{};
    const ipl::AudioBuffer input = view(in, inPointers);
    ipl::AudioBuffer output = view(out, outPointers);
    ipl::OverlapSaveConvolutionEffectDirectParams params;
    params.fftIR = &d.next; // swapped with the response in use when updated
    params.fftIRUpdated = updated;
    params.numChannels = 2;
    params.numSamples = Data::kSamples;
    d.effect.apply(params, input, output);
    if (updated) {
        d.ready.store(false, std::memory_order_release);
    }
}

} // namespace kagami::audio
