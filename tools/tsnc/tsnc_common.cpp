// SPDX-License-Identifier: Apache-2.0
#include "tsnc_common.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace kagami::tsnc {
namespace {

template <typename T>
void appendPod(std::vector<std::uint8_t>& out, const T& value) {
    const std::size_t pos = out.size();
    out.resize(pos + sizeof(T));
    std::memcpy(std::span<std::uint8_t>(out).subspan(pos).data(), &value, sizeof(T));
}

void appendBytes(std::vector<std::uint8_t>& out, std::span<const std::byte> bytes) {
    const std::size_t pos = out.size();
    out.resize(pos + bytes.size());
    std::memcpy(std::span<std::uint8_t>(out).subspan(pos).data(), bytes.data(), bytes.size());
}

template <typename T>
bool readPod(std::span<const std::uint8_t>& cursor, T& out) {
    if (cursor.size() < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, cursor.data(), sizeof(T));
    cursor = cursor.subspan(sizeof(T));
    return true;
}

struct FileHeader {
    std::uint32_t magic = kMagic;
    std::uint32_t version = kFormatVersion;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channelCount = 0;
    std::uint32_t latentCount = 0;
};

struct PlaneHeader {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t byteSize = 0;
};

} // namespace

std::size_t TsncAsset::payloadBytes() const noexcept {
    std::size_t total = sizeof(FileHeader) + (weightsFp16.size() * sizeof(std::uint16_t));
    for (const LatentPlane& plane : latents) {
        total += sizeof(PlaneHeader) + plane.bc1Bytes.size();
    }
    return total;
}

std::array<std::uint32_t, kMaxLatents> latentDivisors(QualityPreset preset) noexcept {
    switch (preset) {
    case QualityPreset::Low:
        return {2U, 2U, 2U, 4U, 4U};
    case QualityPreset::Medium:
        return {1U, 2U, 2U, 2U, 4U};
    case QualityPreset::High:
        return {1U, 1U, 2U, 2U, 4U};
    }
    return {1U, 2U, 2U, 2U, 4U};
}

Result<std::vector<std::uint8_t>> serializeAsset(const TsncAsset& asset) {
    if (asset.width == 0 || asset.height == 0 || (asset.width % 4U) != 0 ||
        (asset.height % 4U) != 0) {
        return makeError(ErrorCode::InvalidArgument,
                         "TSNC asset extent must be non-zero multiples of 4");
    }
    if (asset.channelCount == 0 || asset.channelCount > kOutputDim) {
        return makeError(ErrorCode::InvalidArgument, "TSNC channelCount must be in [1, 16]");
    }
    if (asset.latents.empty() || asset.latents.size() > kMaxLatents) {
        return makeError(ErrorCode::InvalidArgument, "TSNC latent count must be in [1, 5]");
    }

    std::vector<std::uint8_t> out;
    out.reserve(asset.payloadBytes());
    appendPod(out, FileHeader{.magic = kMagic,
                              .version = kFormatVersion,
                              .width = asset.width,
                              .height = asset.height,
                              .channelCount = asset.channelCount,
                              .latentCount = static_cast<std::uint32_t>(asset.latents.size())});

    for (const LatentPlane& plane : asset.latents) {
        if (plane.width == 0 || plane.height == 0 || (plane.width % 4U) != 0 ||
            (plane.height % 4U) != 0) {
            return makeError(ErrorCode::InvalidArgument,
                             "TSNC latent extent must be non-zero multiples of 4");
        }
        const std::size_t expected =
            (std::size_t{plane.width} / 4U) * (std::size_t{plane.height} / 4U) * 8U;
        if (plane.bc1Bytes.size() != expected) {
            return makeError(ErrorCode::InvalidArgument, "TSNC BC1 plane byte size mismatch");
        }
        appendPod(out, PlaneHeader{.width = plane.width,
                                   .height = plane.height,
                                   .byteSize = static_cast<std::uint32_t>(plane.bc1Bytes.size())});
        out.insert(out.end(), plane.bc1Bytes.begin(), plane.bc1Bytes.end());
    }

    appendBytes(out, std::as_bytes(std::span<const std::uint16_t>(asset.weightsFp16)));
    return out;
}

Result<TsncAsset> deserializeAsset(std::span<const std::uint8_t> bytes) {
    std::span<const std::uint8_t> cursor = bytes;
    FileHeader header{};
    if (!readPod(cursor, header)) {
        return makeError(ErrorCode::InvalidArgument, "truncated TSNC header");
    }
    if (header.magic != kMagic || header.version != kFormatVersion) {
        return makeError(ErrorCode::InvalidArgument, "invalid TSNC magic or version");
    }
    if (header.width == 0 || header.height == 0 || (header.width % 4U) != 0 ||
        (header.height % 4U) != 0 || header.channelCount == 0 || header.channelCount > kOutputDim ||
        header.latentCount == 0 || header.latentCount > kMaxLatents) {
        return makeError(ErrorCode::InvalidArgument, "invalid TSNC header dimensions");
    }

    TsncAsset asset{
        .width = header.width, .height = header.height, .channelCount = header.channelCount};
    asset.latents.reserve(header.latentCount);
    for (std::uint32_t i = 0; i < header.latentCount; ++i) {
        PlaneHeader ph{};
        if (!readPod(cursor, ph)) {
            return makeError(ErrorCode::InvalidArgument, "truncated TSNC plane header");
        }
        if (ph.width == 0 || ph.height == 0 || (ph.width % 4U) != 0 || (ph.height % 4U) != 0) {
            return makeError(ErrorCode::InvalidArgument, "invalid TSNC plane extent");
        }
        const std::size_t expected =
            (std::size_t{ph.width} / 4U) * (std::size_t{ph.height} / 4U) * 8U;
        if (ph.byteSize != expected || cursor.size() < expected) {
            return makeError(ErrorCode::InvalidArgument, "truncated or mismatched TSNC BC1 plane");
        }
        LatentPlane plane{.width = ph.width, .height = ph.height};
        plane.bc1Bytes.assign(cursor.begin(),
                              cursor.begin() + static_cast<std::ptrdiff_t>(expected));
        cursor = cursor.subspan(expected);
        asset.latents.push_back(std::move(plane));
    }

    const std::size_t weightBytes = asset.weightsFp16.size() * sizeof(std::uint16_t);
    if (cursor.size() != weightBytes) {
        return makeError(ErrorCode::InvalidArgument, "TSNC weight section size mismatch");
    }
    std::memcpy(asset.weightsFp16.data(), cursor.data(), weightBytes);
    return asset;
}

std::uint16_t floatToHalf(float value) noexcept {
    if (!std::isfinite(value)) {
        return value < 0.0F ? 0xFBFFU : 0x7BFFU;
    }
    value = std::clamp(value, -65504.0F, 65504.0F);
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const std::uint32_t sign = (bits >> 16U) & 0x8000U;
    const auto exp = static_cast<std::int32_t>((bits >> 23U) & 0xFFU) - 127 + 15;
    std::uint32_t mant = bits & 0x7FFFFFU;
    if (exp <= 0) {
        if (exp < -10) {
            return static_cast<std::uint16_t>(sign);
        }
        mant |= 0x800000U;
        const auto shift = static_cast<std::uint32_t>(14 - exp);
        const std::uint32_t roundBit = 1U << (shift - 1U);
        std::uint32_t halfMant = mant >> shift;
        const std::uint32_t rem = mant & ((1U << shift) - 1U);
        if (rem > roundBit || (rem == roundBit && (halfMant & 1U) != 0U)) {
            ++halfMant;
        }
        return static_cast<std::uint16_t>(sign | halfMant);
    }
    if (exp >= 31) {
        return static_cast<std::uint16_t>(sign | 0x7BFFU);
    }
    const std::uint32_t roundBit = 0x1000U;
    const std::uint32_t rem = mant & 0x1FFFU;
    std::uint32_t halfMant = mant >> 13U;
    if (rem > roundBit || (rem == roundBit && (halfMant & 1U) != 0U)) {
        ++halfMant;
        if (halfMant == 0x400U) {
            return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp + 1) << 10U));
        }
    }
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10U) | halfMant);
}

float halfToFloat(std::uint16_t bits) noexcept {
    const std::uint32_t h = bits;
    const std::uint32_t sign = (h & 0x8000U) << 16U;
    const std::uint32_t exp = (h >> 10U) & 0x1FU;
    const std::uint32_t mant = h & 0x3FFU;
    if (exp == 0) {
        const float mag = std::ldexp(static_cast<float>(mant), -24);
        return sign != 0 ? -mag : mag;
    }
    if (exp == 31) {
        return sign != 0 ? -65504.0F : 65504.0F;
    }
    return std::bit_cast<float>(sign | ((exp + 112U) << 23U) | (mant << 13U));
}

} // namespace kagami::tsnc
