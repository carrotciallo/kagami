// SPDX-License-Identifier: Apache-2.0
#pragma once

// Programmer-error checks (AGENTS.md §4.5). A failed assertion is a broken invariant, not a
// recoverable error: it reports the expression and location, then aborts.
//
// KAGAMI_ASSERT is active in every build type. KAGAMI_DEBUG_ASSERT compiles away when NDEBUG
// is defined and is reserved for checks on per-element hot paths.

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

#ifdef NDEBUG
#define KAGAMI_DEBUG_ASSERT(condition, message) static_cast<void>(0)
#else
#define KAGAMI_DEBUG_ASSERT(condition, message) KAGAMI_ASSERT(condition, message)
#endif
// NOLINTEND(cppcoreguidelines-macro-usage)
