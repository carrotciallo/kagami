// SPDX-License-Identifier: Apache-2.0
// Ray query objects per opaque lighting kernel, read from the compiled SPIR-V. RADV reserves an
// LDS traversal stack for each ray query object in the module, including ones in branches it
// later removes as dead. A glass-only branch behind a runtime bool therefore still cost the
// opaque gi_trace LDS and occupancy: 10 objects instead of 6, 20 KiB LDS and 3 subgroups per SIMD
// instead of 5 (docs/rendering.md §3.1). Raise a bound only with a measurement.

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

constexpr std::uint32_t kMagic = 0x07230203U;
constexpr std::uint16_t kOpEntryPoint = 15;
constexpr std::uint16_t kOpTypePointer = 32;
constexpr std::uint16_t kOpFunction = 54;
constexpr std::uint16_t kOpFunctionEnd = 56;
constexpr std::uint16_t kOpFunctionCall = 57;
constexpr std::uint16_t kOpVariable = 59;
constexpr std::uint16_t kOpTypeRayQueryKHR = 4472;
constexpr std::uint32_t kStorageFunction = 7;

struct Function {
    std::size_t rayQueries = 0;
    std::vector<std::uint32_t> calls;
};

struct Module {
    std::unordered_map<std::string, std::uint32_t> entryPoints;
    std::unordered_map<std::uint32_t, Function> functions;
};

std::vector<std::uint32_t> readWords(const std::filesystem::path& path) {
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

std::string literalString(const std::vector<std::uint32_t>& words, std::size_t first,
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

Module parse(const std::filesystem::path& path) {
    const std::vector<std::uint32_t> words = readWords(path);
    Module module;
    std::uint32_t rayQueryType = 0;
    std::unordered_map<std::uint32_t, bool> rayQueryPointer;
    Function* current = nullptr;
    for (std::size_t i = 5; i < words.size();) {
        const auto count = static_cast<std::size_t>(words[i] >> 16U);
        const auto op = static_cast<std::uint16_t>(words[i] & 0xFFFFU);
        REQUIRE(count > 0);
        REQUIRE(i + count <= words.size());
        if (op == kOpEntryPoint) {
            module.entryPoints[literalString(words, i + 3, i + count)] = words[i + 2];
        } else if (op == kOpTypeRayQueryKHR) {
            rayQueryType = words[i + 1];
        } else if (op == kOpTypePointer) {
            rayQueryPointer[words[i + 1]] =
                words[i + 2] == kStorageFunction && words[i + 3] == rayQueryType;
        } else if (op == kOpFunction) {
            current = &module.functions[words[i + 2]];
        } else if (op == kOpFunctionEnd) {
            current = nullptr;
        } else if (op == kOpFunctionCall && current != nullptr) {
            current->calls.push_back(words[i + 3]);
        } else if (op == kOpVariable && current != nullptr && rayQueryPointer[words[i + 1]]) {
            ++current->rayQueries;
        }
        i += count;
    }
    return module;
}

// Ray query objects an entry point has once every call is inlined, as the driver sees it. SPIR-V
// forbids recursion, so the walk ends; the step bound only guards against a malformed module.
std::size_t inlinedRayQueries(const Module& module, std::uint32_t entry) {
    std::size_t total = 0;
    std::vector<std::uint32_t> pending{entry};
    for (std::size_t steps = 0; !pending.empty(); ++steps) {
        REQUIRE(steps < 100000);
        const std::uint32_t function = pending.back();
        pending.pop_back();
        const auto it = module.functions.find(function);
        REQUIRE(it != module.functions.end());
        total += it->second.rayQueries;
        pending.insert(pending.end(), it->second.calls.begin(), it->second.calls.end());
    }
    return total;
}

std::size_t rayQueries(std::string_view shader, std::string_view entry) {
    const Module module =
        parse(std::filesystem::path(KAGAMI_SHADER_DIR) / (std::string(shader) + ".spv"));
    const auto it = module.entryPoints.find(std::string(entry));
    REQUIRE_MESSAGE(it != module.entryPoints.end(), "no entry point " << entry << " in " << shader);
    return inlinedRayQueries(module, it->second);
}

} // namespace

TEST_CASE("Opaque lighting kernels carry none of the glass kernels' ray queries") {
    struct Bound {
        std::string_view shader;
        std::string_view entry;
        std::size_t maximum;
    };
    // GI: the GI ray, NEE at its hit, the secondary ray and NEE at its hit; extended materials add
    // a transmissive shadow query to each NEE. Training: one ray and one NEE.
    constexpr std::array kBounds{
        Bound{.shader = "gi_trace_base", .entry = "giTraceMain", .maximum = 4},
        Bound{.shader = "gi_trace", .entry = "giTraceMain", .maximum = 6},
        Bound{.shader = "gi_trace_base", .entry = "giTraceSparseMain", .maximum = 4},
        Bound{.shader = "gi_trace", .entry = "giTraceSparseMain", .maximum = 6},
        // Sparse GI (§5.2.1): reuse keeps the final visibility ray; upsampling traces none.
        Bound{.shader = "gi_reuse", .entry = "giReuseSparseMain", .maximum = 2},
        Bound{.shader = "gi_reuse", .entry = "giUpsampleMain", .maximum = 0},
        Bound{.shader = "cache_base", .entry = "cacheUpdateMain", .maximum = 2},
        Bound{.shader = "cache", .entry = "cacheUpdateMain", .maximum = 3},
    };
    for (const Bound& bound : kBounds) {
        CAPTURE(bound.shader);
        CAPTURE(bound.entry);
        const std::size_t count = rayQueries(bound.shader, bound.entry);
        MESSAGE(bound.shader << ":" << bound.entry << " ray queries " << count);
        CHECK(count <= bound.maximum);
    }
    // The glass kernels need the interface loop, so they keep more.
    CHECK(rayQueries("gi_trace", "giTraceGlassMain") > rayQueries("gi_trace", "giTraceMain"));
    CHECK(rayQueries("gi_trace", "giTraceSparseGlassMain") >
          rayQueries("gi_trace", "giTraceSparseMain"));
    CHECK(rayQueries("cache", "cacheUpdateGlassMain") > rayQueries("cache", "cacheUpdateMain"));
}
