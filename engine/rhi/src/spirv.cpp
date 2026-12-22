// SPDX-License-Identifier: Apache-2.0

#include <kagami/core/error.hpp>
#include <kagami/rhi/spirv.hpp>

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::rhi {

Result<std::vector<std::uint32_t>> loadSpirv(std::string_view directory, std::string_view name) {
    const std::string path = std::string(directory) + "/" + std::string(name) + ".spv";
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return makeError(ErrorCode::NotFound, "cannot open shader " + path);
    }
    const auto size = static_cast<std::size_t>(file.tellg());
    if (size == 0 || size % sizeof(std::uint32_t) != 0) {
        return makeError(ErrorCode::Io, "malformed SPIR-V " + path);
    }
    std::vector<std::uint32_t> words(size / sizeof(std::uint32_t));
    file.seekg(0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): byte view of the word buffer.
    file.read(reinterpret_cast<char*>(words.data()), static_cast<std::streamsize>(size));
    if (!file) {
        return makeError(ErrorCode::Io, "cannot read shader " + path);
    }
    return words;
}

} // namespace kagami::rhi
