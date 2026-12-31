// SPDX-License-Identifier: Apache-2.0
// What the vendors' upscalers share (docs/rendering.md §7.5): extents and failures.

#include "vendor_upscalers.hpp"

#include <kagami/core/log.hpp>

#include <cmath>

namespace kagami::rhi {
namespace {

// Null in builds without the SDK.
#ifdef KAGAMI_HAS_NGX
constexpr const VendorBackend* kNgx = &kNgxBackend;
#else
constexpr const VendorBackend* kNgx = nullptr;
#endif
#ifdef KAGAMI_HAS_FSR4
constexpr const VendorBackend* kFsr4 = &kFsr4Backend;
#else
constexpr const VendorBackend* kFsr4 = nullptr;
#endif
#ifdef KAGAMI_HAS_XESS
constexpr const VendorBackend* kXess = &kXessBackend;
#else
constexpr const VendorBackend* kXess = nullptr;
#endif
#ifdef KAGAMI_HAS_OIDN
constexpr const VendorBackend* kOidn = &kOidnBackend;
#else
constexpr const VendorBackend* kOidn = nullptr;
#endif

[[nodiscard]] const VendorBackend* backendOf(VendorUpscaler upscaler) {
    switch (upscaler) {
    case VendorUpscaler::Dlss:
    case VendorUpscaler::DlssRayReconstruction:
        return kNgx;
    case VendorUpscaler::Fsr4:
        return kFsr4;
    case VendorUpscaler::Xess:
        return kXess;
    case VendorUpscaler::Oidn:
        return kOidn;
    }
    return nullptr;
}

[[nodiscard]] bool record(detail::CommandListState& s, VendorUpscaler upscaler,
                          const CommandList::Upscale& frame,
                          const CommandList::ReconstructionGuides* guides) {
    KAGAMI_ASSERT(!s.inRendering, "a vendor's upscaler inside dynamic rendering");
    auto& feature = s.device->vendorFeature(upscaler);
    const VendorBackend* backend = backendOf(upscaler);
    KAGAMI_ASSERT(backend != nullptr && feature.output.width != 0,
                  "upscaling without a prepareUpscaler() that returned true");
    KAGAMI_ASSERT(std::isfinite(frame.exposure) && frame.exposure > 0.0F,
                  "upscaling needs a positive exposure");
    KAGAMI_ASSERT(frame.extent.width <= feature.input.width &&
                      frame.extent.height <= feature.input.height,
                  "upscaling above the prepared input extent");
    if (feature.failed) {
        return false;
    }
    // The libraries can replace both bind points, including on a failure.
    s.globalSetBound.fill(false);
    feature.failed = !backend->upscale(*s.device, s.commandBuffer, upscaler, frame, guides);
    if (feature.failed) {
        logWarn("rhi: upscaling {}x{} to {}x{} failed", feature.input.width, feature.input.height,
                feature.output.width, feature.output.height);
    }
    return !feature.failed;
}

} // namespace

bool Device::upscalerAvailable(VendorUpscaler upscaler) {
    const VendorBackend* backend = backendOf(upscaler);
    return backend != nullptr && backend->available(*impl_, upscaler);
}

Result<bool> Device::prepareUpscaler(VendorUpscaler upscaler, platform::Extent input,
                                     platform::Extent output) {
    auto& feature = impl_->vendorFeature(upscaler);
    if (feature.input != input || feature.output != output) {
        feature.failed = false;
        if (auto released = releaseUpscaler(upscaler); !released) {
            return std::unexpected(released.error());
        }
    }
    if (feature.failed || !upscalerAvailable(upscaler)) {
        return false;
    }
    feature.input = input;
    feature.output = output;
    return true;
}

Result<void> Device::releaseUpscaler(VendorUpscaler upscaler) {
    auto& feature = impl_->vendorFeature(upscaler);
    if (feature.created) {
        if (auto idle = waitIdle(); !idle) {
            return idle;
        }
        backendOf(upscaler)->release(*impl_, upscaler);
        feature.created = false;
    }
    // A dispatch can fail after creation. Keep only the failed extents to suppress retries.
    if (!feature.failed) {
        feature = {};
    }
    return {};
}

void Device::Impl::releaseUpscalers() {
    for (const auto upscaler : {VendorUpscaler::Dlss, VendorUpscaler::DlssRayReconstruction,
                                VendorUpscaler::Fsr4, VendorUpscaler::Xess, VendorUpscaler::Oidn}) {
        if (vendorFeature(upscaler).created) {
            backendOf(upscaler)->release(*this, upscaler);
        }
    }
    releaseNgx();
}

bool CommandList::tryUpscale(VendorUpscaler upscaler, const Upscale& frame) {
    return record(detail::openCommandList(state_, frame_), upscaler, frame, nullptr);
}

bool CommandList::tryRayReconstruction(VendorUpscaler upscaler, const Upscale& frame,
                                       const ReconstructionGuides& guides) {
    return record(detail::openCommandList(state_, frame_), upscaler, frame, &guides);
}

} // namespace kagami::rhi
