// SPDX-License-Identifier: Apache-2.0
#pragma once

// Run-time loading of the vendors' Windows libraries (fsr4.cpp, xess.cpp).

#include "vulkan.hpp"

#include <filesystem>

namespace kagami::rhi {

/// Loads `name` from the directory of the executable, in development builds else from
/// `developmentDirectory`. Null on a failure. Stays loaded.
[[nodiscard]] inline HMODULE
loadVendorLibrary(const wchar_t* name, [[maybe_unused]] const wchar_t* developmentDirectory) {
    HMODULE library = LoadLibraryExW(
        name, nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
#ifndef KAGAMI_SHIPPING
    if (library == nullptr) {
        auto path = std::filesystem::path(developmentDirectory) / name;
        library =
            LoadLibraryExW(path.make_preferred().c_str(), nullptr,
                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    }
#endif
    return library;
}

/// Null if `library` does not export `name`.
template <typename Function>
[[nodiscard]] Function entryPoint(HMODULE library, const char* name) {
    // Through void*: a direct FARPROC cast trips -Wcast-function-type.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): GetProcAddress result
    return reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(library, name)));
}

} // namespace kagami::rhi
