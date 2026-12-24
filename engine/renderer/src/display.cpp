// SPDX-License-Identifier: Apache-2.0
// DRT presets (docs/rendering.md §10.3) and the AcesParams buffer of each display transform.

#include "aces.hpp"
#include "renderer_impl.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace kagami::renderer {
namespace {

/// SDR and the HDR presets; one more display transform costs a new fit when it is back.
constexpr std::size_t kMaxAcesBuffers = 8;

} // namespace

DisplayTransform drtPreset(DrtPreset preset, DrtLook look, double displayPeakNits,
                           const std::optional<color::RgbColorSpace>& displayPrimaries) {
    const auto make = [look](float peakNits, const color::RgbColorSpace& limiting) {
        return DisplayTransform{.peakNits = peakNits, .limiting = limiting, .look = look};
    };
    switch (preset) {
    case DrtPreset::Sdr:
        return make(100.0F, color::kRec709);
    case DrtPreset::Hdr500:
        return make(500.0F, color::kP3D65);
    case DrtPreset::Hdr1000:
        return make(1000.0F, color::kP3D65);
    case DrtPreset::Hdr2000:
        return make(2000.0F, color::kP3D65);
    case DrtPreset::Hdr4000:
        return make(4000.0F, color::kP3D65);
    case DrtPreset::Hdr1000Rec2020:
        return make(1000.0F, color::kRec2020);
    case DrtPreset::Matched:
        return make(static_cast<float>(std::clamp(displayPeakNits, 400.0, 4000.0)),
                    displayPrimaries.value_or(color::kP3D65));
    }
    KAGAMI_ASSERT(false, "unknown DRT preset");
    return {};
}

rhi::HdrMetadata hdrMetadata(const DisplayTransform& transform) {
    // The content's average is not measured, so it keeps the default as far as the peak allows.
    const rhi::HdrMetadata defaults;
    return {.primaries = transform.limiting,
            .maxLuminance = transform.peakNits,
            .minLuminance = defaults.minLuminance,
            .maxContentLightLevel = transform.peakNits,
            .maxFrameAverageLightLevel =
                std::min(defaults.maxFrameAverageLightLevel, transform.peakNits)};
}

Result<std::uint64_t> Renderer::Impl::acesParams(const DisplayTransform& transform, bool hdr) {
    const auto found = std::ranges::find_if(aces, [&](const AcesBuffer& entry) {
        return entry.peakNits == transform.peakNits && entry.limiting == transform.limiting &&
               entry.hdr == hdr;
    });
    if (found != aces.end()) {
        std::rotate(found, found + 1, aces.end());
        return device->bufferAddress(aces.back().buffer);
    }
    auto buffer = device->createBuffer(rhi::BufferDesc{.size = sizeof(gpu::AcesParams),
                                                       .usage = rhi::BufferUsage::Storage,
                                                       .location = rhi::MemoryLocation::Upload,
                                                       .category = rhi::MemoryCategory::Staging,
                                                       .debugName = "aces_params"});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    // HDR10 and scRGB both take the DRT output in Rec.2020 (§10.1).
    const gpu::AcesParams params = detail::makeAcesParams(transform.peakNits, transform.limiting,
                                                          hdr ? color::kRec2020 : color::kRec709);
    std::memcpy(device->mappedBytes(*buffer).data(), &params, sizeof(params));
    if (aces.size() == kMaxAcesBuffers) {
        device->destroyBuffer(aces.front().buffer); // Waits for the frames that read it.
        aces.erase(aces.begin());
    }
    aces.push_back({transform.peakNits, transform.limiting, hdr, *buffer});
    return device->bufferAddress(*buffer);
}

} // namespace kagami::renderer
