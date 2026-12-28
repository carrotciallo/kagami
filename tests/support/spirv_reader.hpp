// SPDX-License-Identifier: Apache-2.0
#pragma once

// Minimal SPIR-V word-stream reader shared by CPU shader tests (no Vulkan SDK or SPIRV-Tools).

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace kagami::spirv_test {

inline constexpr std::uint32_t kMagic = 0x07230203U;

inline constexpr std::uint16_t kOpEntryPoint = 15;
inline constexpr std::uint16_t kOpTypeVector = 23;
inline constexpr std::uint16_t kOpTypeMatrix = 24;
inline constexpr std::uint16_t kOpTypeArray = 28;
inline constexpr std::uint16_t kOpTypeRuntimeArray = 29;
inline constexpr std::uint16_t kOpTypeStruct = 30;
inline constexpr std::uint16_t kOpTypePointer = 32;
inline constexpr std::uint16_t kOpConstantTrue = 41;
inline constexpr std::uint16_t kOpConstantFalse = 42;
inline constexpr std::uint16_t kOpConstant = 43;
inline constexpr std::uint16_t kOpConstantComposite = 44;
inline constexpr std::uint16_t kOpConstantSampler = 45;
inline constexpr std::uint16_t kOpConstantNull = 46;
inline constexpr std::uint16_t kOpSpecConstantTrue = 48;
inline constexpr std::uint16_t kOpSpecConstantFalse = 49;
inline constexpr std::uint16_t kOpSpecConstant = 50;
inline constexpr std::uint16_t kOpSpecConstantComposite = 51;
inline constexpr std::uint16_t kOpSpecConstantOp = 52;
inline constexpr std::uint16_t kOpFunction = 54;
inline constexpr std::uint16_t kOpFunctionParameter = 55;
inline constexpr std::uint16_t kOpFunctionEnd = 56;
inline constexpr std::uint16_t kOpFunctionCall = 57;
inline constexpr std::uint16_t kOpVariable = 59;
inline constexpr std::uint16_t kOpStore = 62;
inline constexpr std::uint16_t kOpCopyMemory = 63;
inline constexpr std::uint16_t kOpCopyMemorySized = 64;
inline constexpr std::uint16_t kOpAccessChain = 65;
inline constexpr std::uint16_t kOpInBoundsAccessChain = 66;
inline constexpr std::uint16_t kOpPtrAccessChain = 67;
inline constexpr std::uint16_t kOpInBoundsPtrAccessChain = 70;
inline constexpr std::uint16_t kOpCopyObject = 83;
inline constexpr std::uint16_t kOpBitcast = 124;
inline constexpr std::uint16_t kOpSelect = 169;
inline constexpr std::uint16_t kOpAtomicStore = 228;
inline constexpr std::uint16_t kOpAtomicExchange = 229;
inline constexpr std::uint16_t kOpAtomicXor = 242;
inline constexpr std::uint16_t kOpPhi = 245;
inline constexpr std::uint16_t kOpAtomicFlagTestAndSet = 318;
inline constexpr std::uint16_t kOpAtomicFlagClear = 319;
inline constexpr std::uint16_t kOpTypeRayQueryKHR = 4472;
inline constexpr std::uint16_t kOpTypeAccelerationStructureKHR = 5341;
inline constexpr std::uint16_t kOpAtomicFMinEXT = 5614;
inline constexpr std::uint16_t kOpAtomicFMaxEXT = 5615;
inline constexpr std::uint16_t kOpAtomicFAddEXT = 6035;

inline constexpr std::uint32_t kExecutionModelTaskEXT = 5364;
inline constexpr std::uint32_t kExecutionModelMeshEXT = 5365;

inline constexpr std::uint32_t kStorageFunction = 7;
inline constexpr std::uint32_t kStoragePushConstant = 9;
inline constexpr std::uint32_t kStoragePhysicalStorageBuffer = 5349;

[[nodiscard]] inline std::vector<std::uint32_t> readWords(const std::filesystem::path& path) {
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

[[nodiscard]] inline std::string literalString(std::span<const std::uint32_t> words,
                                               std::size_t first, std::size_t end) {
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

template <typename Fn>
void forEachInstruction(std::span<const std::uint32_t> words, const Fn& fn) {
    REQUIRE(words.size() > 5);
    REQUIRE(words[0] == kMagic);
    for (std::size_t i = 5; i < words.size();) {
        const auto count = static_cast<std::size_t>(words[i] >> 16U);
        const auto op = static_cast<std::uint16_t>(words[i] & 0xFFFFU);
        if (count == 0 || i + count > words.size()) {
            FAIL("malformed SPIR-V instruction");
            return;
        }
        fn(op, words.subspan(i, count));
        i += count;
    }
}

} // namespace kagami::spirv_test
