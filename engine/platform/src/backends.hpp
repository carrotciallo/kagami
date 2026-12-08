// SPDX-License-Identifier: Apache-2.0
#pragma once

// Factory functions of the OS-specific window and gamepad backends (src/linux/, src/win32/).

#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/window.hpp>

namespace kagami::platform::detail {

#ifdef _WIN32
[[nodiscard]] Result<std::unique_ptr<Window>> createWin32Window(const WindowDesc& desc);
[[nodiscard]] Result<std::unique_ptr<Gamepads>> createXInputGamepads();
#else
[[nodiscard]] Result<std::unique_ptr<Window>> createWaylandWindow(const WindowDesc& desc);
[[nodiscard]] Result<std::unique_ptr<Gamepads>> createLinuxGamepads();
#endif

/// Framebuffer size for a logical size at a fractional scale, rounding half away from zero as
/// wp-fractional-scale-v1 requires.
[[nodiscard]] Extent scaledExtent(std::uint32_t logicalWidth, std::uint32_t logicalHeight,
                                  double scale) noexcept;

/// Accepts an OS-provided monotonic timestamp if it is plausible (within one second of `now`),
/// otherwise falls back to `now`. Guards against compositors whose clock domain differs.
[[nodiscard]] std::uint64_t plausibleTimestamp(std::uint64_t candidateNs,
                                               std::uint64_t nowNs) noexcept;

} // namespace kagami::platform::detail
