// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/error.hpp>

#include <cstdint>
#include <string_view>
#include <vector>

namespace kagami::rhi {

/// Reads the compiled shader module `<directory>/<name>.spv` (cmake/KagamiSlang.cmake).
[[nodiscard]] Result<std::vector<std::uint32_t>> loadSpirv(std::string_view directory,
                                                           std::string_view name);

} // namespace kagami::rhi
