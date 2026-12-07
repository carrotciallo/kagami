// SPDX-License-Identifier: Apache-2.0
#pragma once

// The only include path to Vulkan (AGENTS.md §1.3): private to engine/rhi/src. Entry points come
// from volk; window-system types are declared just far enough for the surface structs.

#include <volk.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// windows.h must precede vulkan_win32.h (HWND, HANDLE, ...); include sorting would swap them.
// clang-format off
#include <windows.h>
#include <vulkan/vulkan_win32.h>
// clang-format on
#else
struct wl_display;
struct wl_surface;
#include <vulkan/vulkan_wayland.h>
#endif

#include <kagami/core/error.hpp>

#include <vk_mem_alloc.h>

#include <format>
#include <string_view>

namespace kagami::rhi::vk {

[[nodiscard]] std::string_view resultName(VkResult result) noexcept;

/// Maps a failed VkResult to the engine error taxonomy.
[[nodiscard]] inline Error makeVkError(VkResult result, std::string_view what) {
    ErrorCode code = ErrorCode::Internal;
    switch (result) {
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
    case VK_ERROR_OUT_OF_POOL_MEMORY:
    case VK_ERROR_FRAGMENTED_POOL:
        code = ErrorCode::OutOfMemory;
        break;
    case VK_ERROR_DEVICE_LOST:
        code = ErrorCode::DeviceLost;
        break;
    case VK_ERROR_INITIALIZATION_FAILED:
    case VK_ERROR_LAYER_NOT_PRESENT:
    case VK_ERROR_EXTENSION_NOT_PRESENT:
    case VK_ERROR_FEATURE_NOT_PRESENT:
    case VK_ERROR_INCOMPATIBLE_DRIVER:
    case VK_ERROR_FORMAT_NOT_SUPPORTED:
        code = ErrorCode::Unsupported;
        break;
    case VK_TIMEOUT:
        code = ErrorCode::Timeout;
        break;
    case VK_ERROR_SURFACE_LOST_KHR:
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:
        code = ErrorCode::Platform;
        break;
    default:
        break;
    }
    return Error{.code = code, .message = std::format("{}: {}", what, resultName(result))};
}

} // namespace kagami::rhi::vk
