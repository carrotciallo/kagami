// SPDX-License-Identifier: Apache-2.0
#pragma once

// Programmer-error checks (AGENTS.md §4.5). A failed assertion is a broken invariant, not a
// recoverable error: it reports the expression and location, then aborts.
//
// KAGAMI_ASSERT is active in every build type.

#include <source_location>

namespace kagami::detail {

[[noreturn]] void assertFailed(const char* expression, const char* message,
                               std::source_location location) noexcept;

} // namespace kagami::detail

// NOLINTBEGIN(cppcoreguidelines-macro-usage): the expression text needs the preprocessor.
#define KAGAMI_ASSERT(condition, message)                                                          \
    ((condition)                                                                                   \
         ? static_cast<void>(0)                                                                    \
         : ::kagami::detail::assertFailed(#condition, (message), std::source_location::current()))
// NOLINTEND(cppcoreguidelines-macro-usage)
