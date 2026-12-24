// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <initializer_list>
#include <string_view>

namespace kagami::detail {

/// Writes one after the other to stderr and to the file of logToFile(), without a lock.
void writeOutputs(std::initializer_list<std::string_view> texts) noexcept;

} // namespace kagami::detail
