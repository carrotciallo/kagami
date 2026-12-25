// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/window.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dxgi1_6.h>

namespace kagami::platform::detail {

/// What DXGI says about a monitor. A monitor that is not in HDR mode keeps the defaults.
[[nodiscard]] DisplayColorInfo toDisplayColor(const DXGI_OUTPUT_DESC1& output);

/// Enumerates the adapters: call it when the monitor or its mode changed, not every frame.
[[nodiscard]] DisplayColorInfo queryDisplayColor(HMONITOR monitor);

} // namespace kagami::platform::detail
