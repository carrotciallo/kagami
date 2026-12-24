// SPDX-License-Identifier: Apache-2.0
#include "log_output.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/error.hpp>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace kagami {

namespace detail {

void assertFailed(const char* expression, const char* message,
                  std::source_location location) noexcept {
    // Past the lock of the logger, which this thread may hold, and without the heap, which may be
    // what broke.
    std::array<char, 16> line{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,cert-err33-c): a number of 10 digits fits
    std::snprintf(line.data(), line.size(), ":%u (", static_cast<unsigned>(location.line()));
    writeOutputs({"KAGAMI_ASSERT failed: ", expression, "\n  message: ", message, "\n  at ",
                  location.file_name(), line.data(), location.function_name(), ")\n"});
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
