// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdlib>
#include <string>

namespace kagami::test {

/// Value of an environment variable, empty when unset. MSVC deprecates std::getenv (C4996).
inline std::string environmentValue(const char* name) {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) {
        return {};
    }
    std::string result(value);
    std::free(value); // NOLINT(cppcoreguidelines-no-malloc): _dupenv_s allocates with malloc
    return result;
#else
    const char* value = std::getenv(name); // NOLINT(concurrency-mt-unsafe): test setup
    return value != nullptr ? std::string(value) : std::string();
#endif
}

} // namespace kagami::test
