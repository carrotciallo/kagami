// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// imm.h depends on the Win32 types declared by windows.h.
// clang-format off
#include <windows.h>
#include <imm.h>
// clang-format on

namespace kagami::platform::detail {

using CompositionStringReader = decltype(&ImmGetCompositionStringW);

/// Sets only the string reader; tests exercise the real window proc with synthetic messages.
CompositionStringReader setCompositionStringReaderForTest(CompositionStringReader reader);

} // namespace kagami::platform::detail
