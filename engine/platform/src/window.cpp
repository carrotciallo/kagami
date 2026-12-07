// SPDX-License-Identifier: Apache-2.0
#include "backends.hpp"

#include <kagami/platform/window.hpp>

#include <cstdlib>

namespace kagami::platform {

std::string_view toString(WindowBackend backend) noexcept {
    switch (backend) {
    case WindowBackend::Auto:
        return "auto";
    case WindowBackend::Wayland:
        return "wayland";
    case WindowBackend::Win32:
        return "win32";
    }
    return "unknown";
}

Result<std::unique_ptr<Window>> Window::create(const WindowDesc& desc) {
#ifdef _WIN32
    if (desc.backend != WindowBackend::Auto && desc.backend != WindowBackend::Win32) {
        return makeError(ErrorCode::Unsupported, "only the Win32 window backend exists on Windows");
    }
    return detail::createWin32Window(desc);
#else
    if (desc.backend != WindowBackend::Auto && desc.backend != WindowBackend::Wayland) {
        return makeError(ErrorCode::Unsupported, "only the Wayland window backend exists on Linux");
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once at window creation
    const char* waylandDisplay = std::getenv("WAYLAND_DISPLAY");
    if (waylandDisplay == nullptr || *waylandDisplay == '\0') {
        return makeError(ErrorCode::Unsupported,
                         "WAYLAND_DISPLAY is not set; Kagami requires a Wayland session on Linux");
    }
    return detail::createWaylandWindow(desc);
#endif
}

} // namespace kagami::platform
