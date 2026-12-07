// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared setup for GPU tests (AGENTS.md §4.3).
//
// KAGAMI_TEST_VALIDATION selects the validation pass: "sync" (Synchronization Validation),
// "gpuav" (GPU-Assisted Validation), "core" or "off". CTest registers every GPU suite once per
// required pass. A suite exits with 77 (skipped) when the host has no Vulkan loader or device,
// or no device meets the capability profile, unless KAGAMI_REQUIRE_GPU=1, which turns those
// cases into failures (developer machines and the self-hosted GPU runner set it).

#include <kagami/core/error.hpp>
#include <kagami/rhi/device.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <ostream> // doctest stringifies std::string_view through operator<<
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {

inline constexpr int kSkipExitCode = 77;

/// Value of an environment variable, empty when unset. MSVC deprecates std::getenv (C4996).
inline std::string environmentValue(const char* name) {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) {
        return {};
    }
    std::string result(value);
    std::free(value); // NOLINT(cppcoreguidelines-no-malloc): _dupenv_s allocates with malloc
    return result;
#else
    const char* value = std::getenv(name); // NOLINT(concurrency-mt-unsafe): test setup
    return value != nullptr ? std::string(value) : std::string();
#endif
}

inline rhi::ValidationMode validationFromEnvironment() {
    const std::string value = environmentValue("KAGAMI_TEST_VALIDATION");
    const std::string_view mode = value.empty() ? std::string_view("core") : value;
    if (mode == "sync") {
        return rhi::ValidationMode::Synchronization;
    }
    if (mode == "gpuav") {
        return rhi::ValidationMode::GpuAssisted;
    }
    if (mode == "off") {
        return rhi::ValidationMode::Off;
    }
    return rhi::ValidationMode::Core;
}

inline bool gpuRequired() {
    return environmentValue("KAGAMI_REQUIRE_GPU") == "1";
}

/// Probes for a usable device before doctest runs. Returns kSkipExitCode, 1 or 0 (proceed).
inline int probeDevice(bool presentation) {
    auto device = rhi::Device::create(
        rhi::DeviceDesc{.validation = validationFromEnvironment(), .presentation = presentation});
    if (device) {
        return 0;
    }
    const bool skippable =
        device.error().code == ErrorCode::NotFound || device.error().code == ErrorCode::Unsupported;
    if (skippable && !gpuRequired()) {
        std::cout << "SKIPPED: " << device.error().message << '\n';
        return kSkipExitCode;
    }
    std::cerr << "device creation failed: " << device.error().message << '\n';
    return 1;
}

inline std::unique_ptr<rhi::Device> createDevice(rhi::DeviceDesc desc = {}) {
    desc.validation = validationFromEnvironment();
    auto device = rhi::Device::create(desc);
    if (!device) {
        FAIL("Device::create failed: " << device.error().message);
    }
    return std::move(*device);
}

/// Fails the test for every validation message received so far.
inline void requireCleanValidation(rhi::Device& device) {
    for (const rhi::ValidationMessage& message : device.takeValidationMessages()) {
        const std::string text =
            std::string(message.error ? "validation error " : "validation warning ") +
            message.messageId + ": " + message.text;
        FAIL_CHECK(text);
    }
    CHECK(device.validationMessageCount() == 0);
}

inline std::vector<std::uint32_t> loadSpirv(std::string_view name) {
    const std::string path = std::string(KAGAMI_RHI_SPIRV_DIR) + "/" + std::string(name) + ".spv";
    std::ifstream file(path, std::ios::binary);
    REQUIRE_MESSAGE(file.good(), "missing SPIR-V " << path);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
    REQUIRE(bytes.size() % 4 == 0);
    std::vector<std::uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), bytes.size());
    return words;
}

template <typename T>
void unwrap(const Result<T>& result, std::string_view what) {
    if (!result) {
        FAIL(what << ": " << result.error().message);
    }
}

} // namespace kagami::test
