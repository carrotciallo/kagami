// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <dlfcn.h>

#include <memory>
#include <type_traits>

namespace kagami::platform {

struct LibraryCloser {
    void operator()(void* library) const noexcept { dlclose(library); }
};
/// Of dlopen().
using SharedLibrary = std::unique_ptr<void, LibraryCloser>;

/// Sets the function pointer `function` to `symbol`. False when the library lacks it.
template <typename Function>
[[nodiscard]] bool resolve(const SharedLibrary& library, Function& function,
                           const char* symbol) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): dlsym result
    function = reinterpret_cast<Function>(dlsym(library.get(), symbol));
    return function != nullptr;
}

} // namespace kagami::platform
