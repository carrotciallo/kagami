// SPDX-License-Identifier: Apache-2.0
// Cross-checks the C++ ABI probe against Slang's own layout reflection (Charter §5).
//
// The scalar-layout session must match the C++ mirrors exactly. A second session without scalar
// layout must *disagree*, which proves the test is sensitive to the layout flag.

#include "abi_probe.hpp"

#include <doctest/doctest.h>
#include <slang-com-ptr.h>
#include <slang.h>

#include <array>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>

namespace {

using kagami::test::AbiInner;
using kagami::test::AbiProbe;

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

// Owns a compile session and exposes the reflected layout of the probe module.
class ProbeLayout {
public:
    explicit ProbeLayout(bool scalarLayout) {
        slang::IGlobalSession& global = globalSession();

        slang::TargetDesc target{};
        target.format = SLANG_SPIRV;
        target.profile = global.findProfile("spirv_1_6");
        target.forceGLSLScalarBufferLayout = scalarLayout;

        slang::SessionDesc desc{};
        desc.targets = &target;
        desc.targetCount = 1;
        desc.defaultMatrixLayoutMode = SLANG_MATRIX_LAYOUT_ROW_MAJOR;
        REQUIRE(SLANG_SUCCEEDED(global.createSession(desc, session_.writeRef())));

        const std::string source = readFile(KAGAMI_ABI_PROBE_SLANG_PATH);
        Slang::ComPtr<slang::IBlob> diagnostics;
        slang::IModule* module = session_->loadModuleFromSourceString(
            "abi_probe", KAGAMI_ABI_PROBE_SLANG_PATH, source.c_str(), diagnostics.writeRef());
        if (diagnostics != nullptr) {
            const std::string_view text(static_cast<const char*>(diagnostics->getBufferPointer()),
                                        diagnostics->getBufferSize());
            FAIL_CHECK("Slang diagnostics: ", text);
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

} // namespace

TEST_CASE("Slang scalar layout matches the C++ shader_lib mirrors") {
    const ProbeLayout probe(/*scalarLayout=*/true);

    slang::TypeLayoutReflection* inner = probe.type("AbiInner");
    CHECK(inner->getSize() == sizeof(AbiInner));
    CHECK(static_cast<std::size_t>(inner->getAlignment()) == alignof(AbiInner));
    checkFields(inner, std::array{
                           expect<AbiInner>("a", offsetof(AbiInner, a), sizeof(AbiInner::a)),
                           expect<AbiInner>("b", offsetof(AbiInner, b), sizeof(AbiInner::b)),
                       });

    slang::TypeLayoutReflection* outer = probe.type("AbiProbe");
    CHECK(outer->getSize() == sizeof(AbiProbe));
    CHECK(static_cast<std::size_t>(outer->getAlignment()) == alignof(AbiProbe));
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

    SUBCASE("float3 array stride") {
        slang::TypeLayoutReflection* array = field(outer, "arr")->getTypeLayout();
        CHECK(array->getElementStride(SLANG_PARAMETER_CATEGORY_UNIFORM) ==
              sizeof(kagami::gpu::Float3));
    }

    SUBCASE("matrices are row-major") {
        for (const char* name : {"t", "m"}) {
            INFO("matrix: ", name);
            CHECK(field(outer, name)->getTypeLayout()->getMatrixLayoutMode() ==
                  SLANG_MATRIX_LAYOUT_ROW_MAJOR);
        }
    }
}

TEST_CASE("Non-scalar layout disagrees with the C++ mirrors (test sensitivity)") {
    const ProbeLayout probe(/*scalarLayout=*/false);
    slang::TypeLayoutReflection* outer = probe.type("AbiProbe");

    CHECK(field(outer, "v")->getOffset() != offsetof(AbiProbe, v));
    CHECK(outer->getSize() != sizeof(AbiProbe));
}
