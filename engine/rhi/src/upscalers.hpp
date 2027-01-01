// SPDX-License-Identifier: Apache-2.0
#pragma once

// The networks behind Device::prepareUpscaler() (upscalers.cpp). Those of GPU vendors exist only
// in builds with their SDKs.

#include "device_impl.hpp"

namespace kagami::rhi {

struct UpscalerBackend {
    /// Whether the GPU, driver and library run `upscaler`. The first call loads the library.
    bool (*available)(Device::Impl& device, Upscaler upscaler);
    /// Records one frame, after creating what UpscalerFeature::created stands for. False after a
    /// failure, which it has logged.
    bool (*upscale)(Device::Impl& device, VkCommandBuffer commandBuffer, Upscaler upscaler,
                    const CommandList::Upscale& frame,
                    const CommandList::ReconstructionGuides& guides);
    /// Frees what `upscaler` holds. The device is idle.
    void (*release)(const Device::Impl& device, Upscaler upscaler);
};

#ifdef KAGAMI_HAS_NGX
extern const UpscalerBackend kNgxBackend; ///< dlss.cpp
#endif
extern const UpscalerBackend kOidnBackend; ///< oidn.cpp
/// Drops what OIDN holds of `image`, which no frame in flight uses any more and is about to go.
void forgetOidnImage(const Device::Impl& device, VkImage image);

} // namespace kagami::rhi
