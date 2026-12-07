// SPDX-License-Identifier: Apache-2.0
#pragma once

// Helpers private to the Linux Wayland backend translation units.

#include "linux/wayland_window.hpp"

namespace kagami::platform::detail {

inline WaylandWindow* self(void* data) noexcept {
    return static_cast<WaylandWindow*>(data);
}

template <typename T>
void destroyIf(T*& object, void (*destroy)(T*)) noexcept {
    if (object != nullptr) {
        destroy(object);
        object = nullptr;
    }
}

/// Dispatches libdecor events (timeoutMs: 0 non-blocking, -1 blocking).
int dispatchLibdecor(const LibdecorApi& api, libdecor* context, int timeoutMs) noexcept;

} // namespace kagami::platform::detail
