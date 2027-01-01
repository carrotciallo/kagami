// SPDX-License-Identifier: Apache-2.0
#pragma once

// The NVIDIA NGX runtime of a device and its ray reconstruction (ngx.cpp). Only included by builds
// with KAGAMI_NGX_ROOT.

#include "device_impl.hpp"

#include <nvsdk_ngx_helpers_vk.h>

namespace kagami::rhi {

struct Device::Impl::NgxState {
    bool initialized = false;
    bool unsupported = false;
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* handle = nullptr;

    /// Null on a device without NGX. The first call for a device starts NGX.
    [[nodiscard]] static NgxState* open(Device::Impl& device);
    /// Whether the GPU, driver and feature library run the feature that `availableKey` names.
    [[nodiscard]] bool prepare(const char* availableKey);
    /// The device must be idle.
    void release();
};

/// `write` for the output of a feature.
[[nodiscard]] NVSDK_NGX_Resource_VK ngxResource(const TextureRecord& texture, bool write);

} // namespace kagami::rhi
