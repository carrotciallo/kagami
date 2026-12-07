// SPDX-License-Identifier: Apache-2.0
// Cross-checks the C++ ABI probe against Slang's own layout reflection (Charter §5).
//
// The reflection session is built from KAGAMI_SLANG_FLAGS, the exact flag list the build passes
// to slangc, so the test cannot drift from the shader build. Sessions with the scalar-layout or
// matrix-layout flag changed must *disagree*, which proves the test is sensitive to both.

#include "abi_probe.hpp"

#include <kagami/shader_lib/aces.hpp>
#include <kagami/shader_lib/passes.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <doctest/doctest.h>
#include <slang-com-ptr.h>
#include <slang.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace {

using kagami::test::AbiAddress;
using kagami::test::AbiInner;
using kagami::test::AbiProbe;
using kagami::test::AbiProbe2;
using kagami::test::AbiTail;
using kagami::test::AbiTailPadded;

std::string readFile(const char* path) {
    std::ifstream stream(path, std::ios::binary);
    REQUIRE_MESSAGE(stream.good(), "cannot open ", path);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

slang::IGlobalSession& globalSession() {
    static const Slang::ComPtr<slang::IGlobalSession> session = [] {
        Slang::ComPtr<slang::IGlobalSession> created;
        REQUIRE(SLANG_SUCCEEDED(slang::createGlobalSession(created.writeRef())));
        return created;
    }();
    return *session;
}

/// The build's slangc flags (cmake/KagamiSlang.cmake), split into arguments.
std::vector<std::string> buildFlags() {
    std::vector<std::string> flags;
    for (const auto part : std::string_view(KAGAMI_SLANG_FLAGS) | std::views::split(' ')) {
        if (!part.empty()) {
            flags.emplace_back(part.begin(), part.end());
        }
    }
    return flags;
}

/// Build flags with `from` replaced by `to` (or removed when `to` is empty).
std::vector<std::string> buildFlagsWith(std::string_view from, std::string_view to) {
    std::vector<std::string> flags = buildFlags();
    const auto it = std::ranges::find(flags, from);
    REQUIRE_MESSAGE(it != flags.end(), "build flag missing: ", from);
    if (to.empty()) {
        flags.erase(it);
    } else {
        *it = to;
    }
    return flags;
}

// Owns a compile session and exposes the reflected layout of the probe module.
class ProbeLayout {
public:
    /// Loads the probe module, or `source` (named `name`) when given.
    explicit ProbeLayout(const std::vector<std::string>& flags, const char* name = "abi_probe",
                         const char* source = nullptr) {
        slang::IGlobalSession& global = globalSession();
        std::vector<const char*> argv;
        argv.reserve(flags.size());
        for (const std::string& flag : flags) {
            argv.push_back(flag.c_str());
        }
        slang::SessionDesc desc{};
        REQUIRE(SLANG_SUCCEEDED(global.parseCommandLineArguments(
            static_cast<int>(argv.size()), argv.data(), &desc, auxAllocation_.writeRef())));
        REQUIRE(SLANG_SUCCEEDED(global.createSession(desc, session_.writeRef())));

        const std::string text =
            source != nullptr ? std::string(source) : readFile(KAGAMI_ABI_PROBE_SLANG_PATH);
        Slang::ComPtr<slang::IBlob> diagnostics;
        slang::IModule* module = session_->loadModuleFromSourceString(
            name, KAGAMI_ABI_PROBE_SLANG_PATH, text.c_str(), diagnostics.writeRef());
        if (diagnostics != nullptr && diagnostics->getBufferSize() > 0) {
            const std::string_view message(
                static_cast<const char*>(diagnostics->getBufferPointer()),
                diagnostics->getBufferSize());
            FAIL_CHECK("Slang diagnostics: ", message);
        }
        REQUIRE(module != nullptr);
        layout_ = module->getLayout(0);
        REQUIRE(layout_ != nullptr);
    }

    [[nodiscard]] slang::TypeLayoutReflection* type(const char* name) const {
        slang::TypeReflection* reflected = layout_->findTypeByName(name);
        REQUIRE_MESSAGE(reflected != nullptr, "type not found: ", name);
        slang::TypeLayoutReflection* typeLayout = layout_->getTypeLayout(reflected);
        REQUIRE(typeLayout != nullptr);
        return typeLayout;
    }

private:
    Slang::ComPtr<ISlangUnknown> auxAllocation_;
    Slang::ComPtr<slang::ISession> session_;
    slang::ProgramLayout* layout_ = nullptr;
};

slang::VariableLayoutReflection* field(slang::TypeLayoutReflection* type, std::string_view name) {
    for (unsigned index = 0; index < type->getFieldCount(); ++index) {
        slang::VariableLayoutReflection* candidate = type->getFieldByIndex(index);
        if (name == candidate->getName()) {
            return candidate;
        }
    }
    FAIL("field not found: ", name);
    return nullptr;
}

struct FieldExpectation {
    std::string_view name;
    std::size_t offset;
    std::size_t size;
};

// The owning struct is a template parameter only to keep call sites self-describing.
template <typename Owner>
constexpr FieldExpectation expect(std::string_view name, std::size_t offset, std::size_t size) {
    static_assert(kagami::gpu::kIsGpuPod<Owner>);
    return FieldExpectation{.name = name, .offset = offset, .size = size};
}

void checkFields(slang::TypeLayoutReflection* type, const auto& expectations) {
    for (const FieldExpectation& expected : expectations) {
        INFO("field: ", expected.name);
        slang::VariableLayoutReflection* reflected = field(type, expected.name);
        CHECK(reflected->getOffset() == expected.offset);
        CHECK(reflected->getTypeLayout()->getSize() == expected.size);
    }
}

/// Size, array stride and alignment must all equal the C++ mirror: no implicit tail padding.
template <typename T>
void checkStruct(const ProbeLayout& probe, const char* name) {
    INFO("struct: ", name);
    slang::TypeLayoutReflection* layout = probe.type(name);
    CHECK(layout->getSize() == sizeof(T));
    CHECK(layout->getStride() == sizeof(T));
    CHECK(static_cast<std::size_t>(layout->getAlignment()) == alignof(T));
}

} // namespace

TEST_CASE("Slang scalar layout matches the C++ shader_lib mirrors") {
    const ProbeLayout probe(buildFlags());

    checkStruct<AbiInner>(probe, "AbiInner");
    checkStruct<AbiTail>(probe, "AbiTail");
    checkStruct<AbiAddress>(probe, "AbiAddress");
    checkStruct<AbiProbe>(probe, "AbiProbe");
    checkStruct<AbiProbe2>(probe, "AbiProbe2");

    checkFields(probe.type("AbiInner"),
                std::array{
                    expect<AbiInner>("a", offsetof(AbiInner, a), sizeof(AbiInner::a)),
                    expect<AbiInner>("b", offsetof(AbiInner, b), sizeof(AbiInner::b)),
                });
    checkFields(
        probe.type("AbiAddress"),
        std::array{
            expect<AbiAddress>("address", offsetof(AbiAddress, address),
                               sizeof(AbiAddress::address)),
            expect<AbiAddress>("count", offsetof(AbiAddress, count), sizeof(AbiAddress::count)),
        });

    slang::TypeLayoutReflection* outer = probe.type("AbiProbe");
    checkFields(outer,
                std::array{
                    expect<AbiProbe>("f", offsetof(AbiProbe, f), sizeof(AbiProbe::f)),
                    expect<AbiProbe>("v", offsetof(AbiProbe, v), sizeof(AbiProbe::v)),
                    expect<AbiProbe>("arr", offsetof(AbiProbe, arr), sizeof(AbiProbe::arr)),
                    expect<AbiProbe>("inner", offsetof(AbiProbe, inner), sizeof(AbiProbe::inner)),
                    expect<AbiProbe>("t", offsetof(AbiProbe, t), sizeof(AbiProbe::t)),
                    expect<AbiProbe>("m", offsetof(AbiProbe, m), sizeof(AbiProbe::m)),
                    expect<AbiProbe>("tail", offsetof(AbiProbe, tail), sizeof(AbiProbe::tail)),
                });

    slang::TypeLayoutReflection* outer2 = probe.type("AbiProbe2");
    checkFields(
        outer2,
        std::array{
            expect<AbiProbe2>("tailStruct", offsetof(AbiProbe2, tailStruct),
                              sizeof(AbiProbe2::tailStruct)),
            expect<AbiProbe2>("afterTail", offsetof(AbiProbe2, afterTail),
                              sizeof(AbiProbe2::afterTail)),
            expect<AbiProbe2>("grid", offsetof(AbiProbe2, grid), sizeof(AbiProbe2::grid)),
            expect<AbiProbe2>("basis", offsetof(AbiProbe2, basis), sizeof(AbiProbe2::basis)),
            expect<AbiProbe2>("beforeAddress", offsetof(AbiProbe2, beforeAddress),
                              sizeof(AbiProbe2::beforeAddress)),
            expect<AbiProbe2>("addr", offsetof(AbiProbe2, addr), sizeof(AbiProbe2::addr)),
            expect<AbiProbe2>("afterAddress", offsetof(AbiProbe2, afterAddress),
                              sizeof(AbiProbe2::afterAddress)),
        });

    SUBCASE("array strides") {
        CHECK(field(outer, "arr")
                  ->getTypeLayout()
                  ->getElementStride(SLANG_PARAMETER_CATEGORY_UNIFORM) ==
              sizeof(kagami::gpu::Float3));
        slang::TypeLayoutReflection* grid = field(outer2, "grid")->getTypeLayout();
        CHECK(grid->getElementStride(SLANG_PARAMETER_CATEGORY_UNIFORM) ==
              sizeof(AbiProbe2::grid[0]));
        CHECK(grid->getElementTypeLayout()->getElementStride(SLANG_PARAMETER_CATEGORY_UNIFORM) ==
              sizeof(kagami::gpu::Float3));
    }

    SUBCASE("matrices are row-major with the mirrored shape") {
        struct MatrixCase {
            slang::TypeLayoutReflection* owner;
            const char* name;
            unsigned rows;
            unsigned columns;
        };
        for (const MatrixCase& matrix : {MatrixCase{outer, "t", 3, 4}, MatrixCase{outer, "m", 4, 4},
                                         MatrixCase{outer2, "basis", 3, 3}}) {
            INFO("matrix: ", matrix.name);
            slang::TypeLayoutReflection* layout = field(matrix.owner, matrix.name)->getTypeLayout();
            CHECK(layout->getMatrixLayoutMode() == SLANG_MATRIX_LAYOUT_ROW_MAJOR);
            CHECK(layout->getRowCount() == matrix.rows);
            CHECK(layout->getColumnCount() == matrix.columns);
        }
    }
}

TEST_CASE("Slang scalar layout matches the renderer ABI (scene, ACES, pass parameters)") {
    std::vector<std::string> flags = buildFlags();
    flags.emplace_back("-I");
    flags.emplace_back(KAGAMI_SHADER_LIB_INCLUDE_DIR);
    const ProbeLayout probe(flags, "renderer_abi", R"(import "kagami/shader_lib/passes.slang";)");
    namespace gpu = kagami::gpu;

    checkStruct<gpu::MeshVertex>(probe, "MeshVertex");
    checkStruct<gpu::Meshlet>(probe, "Meshlet");
    checkStruct<gpu::MeshRecord>(probe, "MeshRecord");
    checkStruct<gpu::InstanceRecord>(probe, "InstanceRecord");
    checkStruct<gpu::MaterialRecord>(probe, "MaterialRecord");
    checkStruct<gpu::LightRecord>(probe, "LightRecord");
    checkStruct<gpu::TaskItem>(probe, "TaskItem");
    checkStruct<gpu::FrameConstants>(probe, "FrameConstants");
    checkStruct<gpu::PickResult>(probe, "PickResult");
    checkStruct<gpu::AcesParams>(probe, "AcesParams");
    checkStruct<gpu::GBufferSlots>(probe, "GBufferSlots");
    checkStruct<gpu::VisBufferParams>(probe, "VisBufferParams");
    checkStruct<gpu::ResolveParams>(probe, "ResolveParams");
    checkStruct<gpu::DirectParams>(probe, "DirectParams");
    checkStruct<gpu::IndirectParams>(probe, "IndirectParams");
    checkStruct<gpu::AccumulateParams>(probe, "AccumulateParams");
    checkStruct<gpu::SpatialParams>(probe, "SpatialParams");
    checkStruct<gpu::DrtParams>(probe, "DrtParams");
    checkStruct<gpu::EncodeParams>(probe, "EncodeParams");
    checkStruct<gpu::PickParams>(probe, "PickParams");

    using gpu::FrameConstants;
    checkFields(
        probe.type("FrameConstants"),
        std::array{
            expect<FrameConstants>("inverseViewProjection",
                                   offsetof(FrameConstants, inverseViewProjection), 64),
            expect<FrameConstants>("frustumPlanes", offsetof(FrameConstants, frustumPlanes), 80),
            expect<FrameConstants>("instances", offsetof(FrameConstants, instances), 8),
            expect<FrameConstants>("environment", offsetof(FrameConstants, environment), 12),
            expect<FrameConstants>("extent", offsetof(FrameConstants, extent), 8),
            expect<FrameConstants>("taskCount", offsetof(FrameConstants, taskCount), 4),
        });
    using gpu::InstanceRecord;
    checkFields(
        probe.type("InstanceRecord"),
        std::array{
            expect<InstanceRecord>("normalToWorld", offsetof(InstanceRecord, normalToWorld), 36),
            expect<InstanceRecord>("mesh", offsetof(InstanceRecord, mesh), 4),
            expect<InstanceRecord>("flags", offsetof(InstanceRecord, flags), 4),
        });
    using gpu::AcesParams;
    checkFields(
        probe.type("AcesParams"),
        std::array{
            expect<AcesParams>("limitCam16ToRgb", offsetof(AcesParams, limitCam16ToRgb), 36),
            expect<AcesParams>("hueSearchLower", offsetof(AcesParams, hueSearchLower), 4),
            expect<AcesParams>("reachM", offsetof(AcesParams, reachM), sizeof(AcesParams::reachM)),
            expect<AcesParams>("cusps", offsetof(AcesParams, cusps), sizeof(AcesParams::cusps)),
            expect<AcesParams>("upperHullGamma", offsetof(AcesParams, upperHullGamma),
                               sizeof(AcesParams::upperHullGamma)),
        });
    using gpu::AccumulateParams;
    checkFields(
        probe.type("AccumulateParams"),
        std::array{
            expect<AccumulateParams>("gbuffer", offsetof(AccumulateParams, gbuffer), 16),
            expect<AccumulateParams>("maxSamples", offsetof(AccumulateParams, maxSamples), 4),
        });
}

TEST_CASE("Implicit tail padding is a real C++/Slang mismatch (rule in shader_lib/types.hpp)") {
    const ProbeLayout probe(buildFlags());
    slang::TypeLayoutReflection* padded = probe.type("AbiTailPadded");
    CHECK(padded->getSize() == 12);
    CHECK(padded->getSize() != sizeof(AbiTailPadded));
}

TEST_CASE("Without scalar layout the mirrors disagree (test sensitivity)") {
    const ProbeLayout probe(buildFlagsWith("-fvk-use-scalar-layout", ""));
    slang::TypeLayoutReflection* outer = probe.type("AbiProbe");
    CHECK(field(outer, "v")->getOffset() != offsetof(AbiProbe, v));
    CHECK(outer->getSize() != sizeof(AbiProbe));
    CHECK(field(probe.type("AbiProbe2"), "afterTail")->getOffset() !=
          offsetof(AbiProbe2, afterTail));
}

TEST_CASE("With column-major matrices the mirrors disagree (test sensitivity)") {
    const ProbeLayout probe(
        buildFlagsWith("-matrix-layout-row-major", "-matrix-layout-column-major"));
    CHECK(field(probe.type("AbiProbe"), "t")->getTypeLayout()->getMatrixLayoutMode() ==
          SLANG_MATRIX_LAYOUT_COLUMN_MAJOR);
}
