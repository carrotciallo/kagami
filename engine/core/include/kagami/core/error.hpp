// SPDX-License-Identifier: Apache-2.0
#pragma once

// Recoverable-error convention (AGENTS.md §4.5): fallible functions return Result<T>.
// Engine code never throws; third-party exceptions are converted at the adapter boundary.

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace kagami {

enum class ErrorCode : std::uint8_t {
    InvalidArgument,
    OutOfMemory,
    NotFound,
    Unsupported,
    Io,
    Platform,
    Timeout,
    DeviceLost,
    Internal,
};

[[nodiscard]] std::string_view toString(ErrorCode code) noexcept;

struct Error {
    ErrorCode code = ErrorCode::Internal;
    std::string message;
};

template <typename T>
using Result = std::expected<T, Error>;

/// Builds the error branch of a Result: `return makeError(ErrorCode::Io, "...");`
[[nodiscard]] inline std::unexpected<Error> makeError(ErrorCode code, std::string message) {
    return std::unexpected<Error>(Error{.code = code, .message = std::move(message)});
}

} // namespace kagami
