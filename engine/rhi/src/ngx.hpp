// SPDX-License-Identifier: Apache-2.0
#pragma once

// The NVIDIA NGX runtime of a device and its features, one history each (ngx.cpp). Only included
// by builds with KAGAMI_NGX_ROOT.

#include "device_impl.hpp"

#include <nvsdk_ngx_helpers_vk.h>

#include <array>
#include <cstddef>

namespace kagami::rhi {

struct Device::Impl::NgxState {
    struct Feature {
        NVSDK_NGX_Parameter* params = nullptr;
        NVSDK_NGX_Handle* handle = nullptr;
        platform::Extent input;
        platform::Extent output;
        bool unsupported = false;
        bool failed = false; ///< Creating or evaluating it, until it is released.
    };
    bool initialized = false;
    std::array<Feature, 2> features;

    [[nodiscard]] Feature& feature(DlssFeature kind) {
        return features.at(static_cast<std::size_t>(kind));
    }

    /// Whether the GPU, driver and feature library run the feature that `availableKey` names. Null
    /// on a device without NGX. The first call for a device starts NGX.
    [[nodiscard]] static NgxState* open(Device::Impl& device);
    [[nodiscard]] static bool prepare(Feature& feature, const char* availableKey);
    /// The device must be idle.
    static void release(Feature& feature);
};

/// `write` for the output of a feature.
[[nodiscard]] NVSDK_NGX_Resource_VK ngxResource(const TextureRecord& texture, bool write);

} // namespace kagami::rhi
