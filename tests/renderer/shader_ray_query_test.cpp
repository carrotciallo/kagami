// SPDX-License-Identifier: Apache-2.0
// Ray query objects per opaque lighting kernel, read from the compiled SPIR-V. RADV reserves an
// LDS traversal stack for each ray query object in the module, including ones in branches it
// later removes as dead. A glass-only branch behind a runtime bool therefore still cost the
// opaque gi_trace LDS and occupancy: 10 objects instead of 6, 20 KiB LDS and 3 subgroups per SIMD
// instead of 5 (docs/rendering.md §3.1). Raise a bound only with a measurement.

#include "spirv_reader.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

namespace spv = kagami::spirv_test;

struct Function {
    std::size_t rayQueries = 0;
    std::vector<std::uint32_t> calls;
};

struct Module {
    std::unordered_map<std::string, std::uint32_t> entryPoints;
    std::unordered_map<std::uint32_t, Function> functions;
};

Module parse(const std::filesystem::path& path) {
    const std::vector<std::uint32_t> words = spv::readWords(path);
    Module module;
    std::uint32_t rayQueryType = 0;
    std::unordered_map<std::uint32_t, bool> rayQueryPointer;
    Function* current = nullptr;
    spv::forEachInstruction(words, [&](std::uint16_t op, std::span<const std::uint32_t> inst) {
        if (op == spv::kOpEntryPoint) {
            module.entryPoints[spv::literalString(inst, 3, inst.size())] = inst[2];
        } else if (op == spv::kOpTypeRayQueryKHR) {
            rayQueryType = inst[1];
        } else if (op == spv::kOpTypePointer) {
            rayQueryPointer[inst[1]] = inst[2] == spv::kStorageFunction && inst[3] == rayQueryType;
        } else if (op == spv::kOpFunction) {
            current = &module.functions[inst[2]];
        } else if (op == spv::kOpFunctionEnd) {
            current = nullptr;
        } else if (op == spv::kOpFunctionCall && current != nullptr) {
            current->calls.push_back(inst[3]);
        } else if (op == spv::kOpVariable && current != nullptr && rayQueryPointer[inst[1]]) {
            ++current->rayQueries;
        }
    });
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
        // Sparse GI (§5.2.1): upsampling traces nothing.
        Bound{.shader = "gi_upsample", .entry = "giUpsampleMain", .maximum = 0},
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
