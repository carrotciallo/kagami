// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace kagami::test::spirv {

inline constexpr std::uint32_t kMagic = 0x07230203U;

inline std::vector<std::uint32_t> readWords(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    REQUIRE_MESSAGE(file.good(), "missing " << path.string());
    const auto bytes = static_cast<std::size_t>(std::filesystem::file_size(path));
    REQUIRE(bytes % sizeof(std::uint32_t) == 0);
    std::vector<char> raw(bytes);
    file.read(raw.data(), static_cast<std::streamsize>(bytes));
    REQUIRE(file.good());
    std::vector<std::uint32_t> words(bytes / sizeof(std::uint32_t));
    std::memcpy(words.data(), raw.data(), bytes);
    REQUIRE(words.size() > 5);
    REQUIRE(words[0] == kMagic);
    return words;
}

inline std::string literalString(const std::vector<std::uint32_t>& words, std::size_t first,
                                 std::size_t end) {
    std::string out;
    for (std::size_t i = first; i < end; ++i) {
        for (std::uint32_t shift = 0; shift < 32; shift += 8) {
            const auto c = static_cast<char>((words[i] >> shift) & 0xFFU);
            if (c == '\0') {
                return out;
            }
            out.push_back(c);
        }
    }
    return out;
}

} // namespace kagami::test::spirv
