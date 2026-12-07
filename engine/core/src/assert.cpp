// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/core/error.hpp>

#include <cstdio>
#include <cstdlib>

namespace kagami {

namespace detail {

void assertFailed(const char* expression, const char* message,
                  std::source_location location) noexcept {
    // Printed directly rather than through the logger: the logger may be what failed.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,cert-err33-c): best-effort abort diagnostic
    std::fprintf(stderr, "KAGAMI_ASSERT failed: %s\n  message: %s\n  at %s:%u (%s)\n", expression,
                 message, location.file_name(), static_cast<unsigned>(location.line()),
                 location.function_name());
    std::fflush(stderr); // NOLINT(cert-err33-c): nothing useful to do on failure while aborting
#ifdef _WIN32
    // The CRT's default abort() shows a modal dialog and requests a WER report, which blocks
    // unattended runs; the diagnostic above is the report.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    std::abort();
}

} // namespace detail

std::string_view toString(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::InvalidArgument:
        return "InvalidArgument";
    case ErrorCode::OutOfMemory:
        return "OutOfMemory";
    case ErrorCode::NotFound:
        return "NotFound";
    case ErrorCode::Unsupported:
        return "Unsupported";
    case ErrorCode::Io:
        return "Io";
    case ErrorCode::Platform:
        return "Platform";
    case ErrorCode::Timeout:
        return "Timeout";
    case ErrorCode::DeviceLost:
        return "DeviceLost";
    case ErrorCode::Internal:
        return "Internal";
    }
    return "Unknown";
}

} // namespace kagami
