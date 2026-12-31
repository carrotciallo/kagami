// SPDX-License-Identifier: Apache-2.0
#pragma once

// The optional upscaler libraries behind Device::prepareUpscaler() (vendor_upscalers.cpp). A
// backend exists only in builds with its SDK.

#include "device_impl.hpp"

namespace kagami::rhi {

struct VendorBackend {
    /// Whether the GPU, driver and library run `upscaler`. The first call loads the library.
    bool (*available)(Device::Impl& device, VendorUpscaler upscaler);
    /// Records one frame, after creating what VendorFeature::created stands for. `guides` only for
    /// VendorUpscaler::DlssRayReconstruction and Oidn. False after a failure, which it has logged.
    bool (*upscale)(Device::Impl& device, VkCommandBuffer commandBuffer, VendorUpscaler upscaler,
                    const CommandList::Upscale& frame,
                    const CommandList::ReconstructionGuides* guides);
    /// Frees what `upscaler` holds. The device is idle.
    void (*release)(const Device::Impl& device, VendorUpscaler upscaler);
};

#ifdef KAGAMI_HAS_NGX
extern const VendorBackend kNgxBackend; ///< dlss.cpp
#endif
#ifdef KAGAMI_HAS_FSR4
extern const VendorBackend kFsr4Backend; ///< fsr4.cpp
#endif
#ifdef KAGAMI_HAS_XESS
extern const VendorBackend kXessBackend; ///< xess.cpp
#endif
#ifdef KAGAMI_HAS_OIDN
extern const VendorBackend kOidnBackend; ///< oidn.cpp
#endif

} // namespace kagami::rhi
