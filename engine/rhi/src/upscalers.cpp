// SPDX-License-Identifier: Apache-2.0
// What the networks share (docs/rendering.md §7.4–§7.5): extents and failures.

#include "upscalers.hpp"

#include <kagami/core/log.hpp>

#include <cmath>

namespace kagami::rhi {
namespace {

// Null in builds without the SDK.
#ifdef KAGAMI_HAS_NGX
constexpr const UpscalerBackend* kNgx = &kNgxBackend;
#else
constexpr const UpscalerBackend* kNgx = nullptr;
#endif

[[nodiscard]] const UpscalerBackend* backendOf(Upscaler upscaler) {
    switch (upscaler) {
    case Upscaler::DlssRayReconstruction:
        return kNgx;
    case Upscaler::Oidn:
        return &kOidnBackend;
    }
    return nullptr;
}

[[nodiscard]] bool record(detail::CommandListState& s, Upscaler upscaler,
                          const CommandList::Upscale& frame,
                          const CommandList::ReconstructionGuides& guides) {
    KAGAMI_ASSERT(!s.inRendering, "a network inside dynamic rendering");
    auto& feature = s.device->upscalerFeature(upscaler);
    const UpscalerBackend* backend = backendOf(upscaler);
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

bool Device::upscalerAvailable(Upscaler upscaler) {
    const UpscalerBackend* backend = backendOf(upscaler);
    return backend != nullptr && backend->available(*impl_, upscaler);
}

Result<bool> Device::prepareUpscaler(Upscaler upscaler, platform::Extent input,
                                     platform::Extent output) {
    auto& feature = impl_->upscalerFeature(upscaler);
    if (feature.input != input || feature.output != output) {
        feature.failed = false;
        feature.outOfMemory = false;
        if (auto released = releaseUpscaler(upscaler); !released) {
            return std::unexpected(released.error());
        }
    }
    if (feature.outOfMemory) {
        return makeError(ErrorCode::OutOfMemory, "the network did not fit in the video memory");
    }
    if (feature.failed || !upscalerAvailable(upscaler)) {
        return false;
    }
    feature.input = input;
    feature.output = output;
    return true;
}

Result<void> Device::releaseUpscaler(Upscaler upscaler) {
    auto& feature = impl_->upscalerFeature(upscaler);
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
    for (const auto upscaler : {Upscaler::Oidn, Upscaler::DlssRayReconstruction}) {
        if (upscalerFeature(upscaler).created) {
            backendOf(upscaler)->release(*this, upscaler);
        }
    }
    releaseNgx();
}

bool CommandList::tryReconstruct(Upscaler upscaler, const Upscale& frame,
                                 const ReconstructionGuides& guides) {
    return record(detail::openCommandList(state_, frame_), upscaler, frame, guides);
}

} // namespace kagami::rhi
