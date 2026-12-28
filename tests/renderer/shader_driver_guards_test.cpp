// SPDX-License-Identifier: Apache-2.0
// Static SPIR-V guards for the four Intel Arc B580 Windows driver (32.0.101.9261) defects
// isolated in #231 (issue #521). Each pattern is valid SPIR-V that passes validation on other GPUs:
//   1. Multi-entry module containing a MeshEXT or TaskEXT stage (#503) — compiler crash.
//   2. Array of acceleration structure descriptors (#504) — non-zero slots miss every ray.
//   3. Store through a PhysicalStorageBuffer pointer derived from chained OpPtrAccessChain (#510)
//      — compiler crash (measured on B580: load-only passes even in a loop; straight-line struct
//      store crashes; scalar loop store passes, and we conservatively reject all stores).
//   4. Dynamic index into a PushConstant array (#519) — dropped writes / VK_ERROR_DEVICE_LOST.

#include "spirv_reader.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

namespace spv = kagami::spirv_test;

constexpr std::uint16_t kOpTypeInt = 21;
constexpr std::uint32_t kExecutionModelFragment = 4;
constexpr std::uint32_t kExecutionModelGLCompute = 5;

enum class PtrKind : std::uint8_t { None, FromPtrAccessChain, Chained };

struct EntryPoint {
    std::uint32_t executionModel = 0;
    std::uint32_t functionId = 0;
    std::string name;
};

struct PointerType {
    std::uint32_t storageClass = 0;
    std::uint32_t pointeeType = 0;
};

struct FunctionInfo {
    std::uint32_t id = 0;
    std::vector<std::uint32_t> params;
    std::vector<std::span<const std::uint32_t>> instructions;
};

struct ParsedModule {
    std::vector<EntryPoint> entryPoints;
    std::unordered_set<std::uint32_t> int32Types;
    std::unordered_set<std::uint32_t> asTypes;
    std::unordered_set<std::uint32_t> constantIds;
    std::unordered_map<std::uint32_t, std::uint32_t> int32Constants;
    std::unordered_map<std::uint32_t, std::uint32_t> compositeElementTypes;
    std::unordered_map<std::uint32_t, std::uint32_t> arrayTypes;
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> structTypes;
    std::unordered_map<std::uint32_t, PointerType> pointerTypes;
    std::unordered_map<std::uint32_t, std::uint32_t> valueTypes;
    std::vector<FunctionInfo> functions;
    std::unordered_map<std::uint32_t, std::size_t> functionIndex;
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> callers;

    [[nodiscard]] bool isPointerWithStorage(std::uint32_t typeId, std::uint32_t storage) const {
        const auto it = pointerTypes.find(typeId);
        return it != pointerTypes.end() && it->second.storageClass == storage;
    }

    [[nodiscard]] std::string formatAllEntryPoints() const {
        if (entryPoints.empty()) {
            return "<none>";
        }
        std::string out;
        for (std::size_t i = 0; i < entryPoints.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            out += entryPoints[i].name;
        }
        return out;
    }

    [[nodiscard]] std::string formatReachingEntryPoints(std::uint32_t fnId) const {
        std::unordered_set<std::uint32_t> visited{fnId};
        std::queue<std::uint32_t> queue;
        queue.push(fnId);
        while (!queue.empty()) {
            const std::uint32_t cur = queue.front();
            queue.pop();
            const auto it = callers.find(cur);
            if (it == callers.end()) {
                continue;
            }
            for (const std::uint32_t caller : it->second) {
                if (visited.insert(caller).second) {
                    queue.push(caller);
                }
            }
        }
        std::string out;
        for (const EntryPoint& ep : entryPoints) {
            if (!visited.contains(ep.functionId)) {
                continue;
            }
            if (!out.empty()) {
                out += ", ";
            }
            out += ep.name;
        }
        return out.empty() ? "<unreachable>" : out;
    }
};

[[nodiscard]] std::string makeMessage(std::string_view moduleName, std::string_view entryPoints,
                                      std::string_view detail) {
    std::string out(moduleName);
    out += ": entry points [";
    out += entryPoints;
    out += "]: ";
    out += detail;
    out += " (#231)";
    return out;
}

[[nodiscard]] bool isConstantOpcode(std::uint16_t op) {
    switch (op) {
    case spv::kOpConstantTrue:
    case spv::kOpConstantFalse:
    case spv::kOpConstant:
    case spv::kOpConstantComposite:
    case spv::kOpConstantSampler:
    case spv::kOpConstantNull:
    case spv::kOpSpecConstantTrue:
    case spv::kOpSpecConstantFalse:
    case spv::kOpSpecConstant:
    case spv::kOpSpecConstantComposite:
    case spv::kOpSpecConstantOp:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] bool isPtrAccessChain(std::uint16_t op) {
    return op == spv::kOpPtrAccessChain || op == spv::kOpInBoundsPtrAccessChain;
}

[[nodiscard]] bool isAccessChain(std::uint16_t op) {
    return op == spv::kOpAccessChain || op == spv::kOpInBoundsAccessChain;
}

[[nodiscard]] bool isAtomicRmw(std::uint16_t op) {
    return (op >= spv::kOpAtomicExchange && op <= spv::kOpAtomicXor) ||
           op == spv::kOpAtomicFlagTestAndSet || op == spv::kOpAtomicFMinEXT ||
           op == spv::kOpAtomicFMaxEXT || op == spv::kOpAtomicFAddEXT;
}

[[nodiscard]] std::uint32_t storePointerOperand(std::uint16_t op,
                                                std::span<const std::uint32_t> inst) {
    if ((op == spv::kOpStore || op == spv::kOpCopyMemory || op == spv::kOpCopyMemorySized ||
         op == spv::kOpAtomicStore || op == spv::kOpAtomicFlagClear) &&
        inst.size() >= 2) {
        return inst[1];
    }
    if (isAtomicRmw(op) && inst.size() >= 4) {
        return inst[3];
    }
    return 0;
}

[[nodiscard]] bool containsAsType(const ParsedModule& mod, std::uint32_t rootTypeId) {
    std::vector<std::uint32_t> worklist{rootTypeId};
    std::unordered_set<std::uint32_t> visited;
    while (!worklist.empty()) {
        const std::uint32_t typeId = worklist.back();
        worklist.pop_back();
        if (mod.asTypes.contains(typeId)) {
            return true;
        }
        if (!visited.insert(typeId).second) {
            continue;
        }
        if (const auto arrayIt = mod.arrayTypes.find(typeId); arrayIt != mod.arrayTypes.end()) {
            worklist.push_back(arrayIt->second);
        }
        if (const auto structIt = mod.structTypes.find(typeId); structIt != mod.structTypes.end()) {
            worklist.insert(worklist.end(), structIt->second.begin(), structIt->second.end());
        }
    }
    return false;
}

void recordModuleDecl(ParsedModule& mod, std::uint16_t op, std::span<const std::uint32_t> inst) {
    if (op == spv::kOpEntryPoint && inst.size() >= 4) {
        mod.entryPoints.push_back(EntryPoint{
            .executionModel = inst[1],
            .functionId = inst[2],
            .name = spv::literalString(inst, 3, inst.size()),
        });
    } else if (op == kOpTypeInt && inst.size() >= 3 && inst[2] == 32) {
        mod.int32Types.insert(inst[1]);
    } else if (op == spv::kOpTypeAccelerationStructureKHR && inst.size() >= 2) {
        mod.asTypes.insert(inst[1]);
    } else if ((op == spv::kOpTypeVector || op == spv::kOpTypeMatrix) && inst.size() >= 3) {
        mod.compositeElementTypes[inst[1]] = inst[2];
    } else if ((op == spv::kOpTypeArray || op == spv::kOpTypeRuntimeArray) && inst.size() >= 3) {
        mod.arrayTypes[inst[1]] = inst[2];
    } else if (op == spv::kOpTypeStruct && inst.size() >= 2) {
        mod.structTypes[inst[1]].assign(inst.begin() + 2, inst.end());
    } else if (op == spv::kOpTypePointer && inst.size() >= 4) {
        mod.pointerTypes[inst[1]] = PointerType{.storageClass = inst[2], .pointeeType = inst[3]};
    } else if (isConstantOpcode(op) && inst.size() >= 3) {
        mod.constantIds.insert(inst[2]);
        if (op == spv::kOpConstant && inst.size() >= 4 && mod.int32Types.contains(inst[1])) {
            mod.int32Constants[inst[2]] = inst[3];
        }
    } else if (op == spv::kOpVariable && inst.size() >= 4) {
        mod.valueTypes[inst[2]] = inst[1];
    }
}

void recordFunctionInst(ParsedModule& mod, FunctionInfo& current, std::uint16_t op,
                        std::span<const std::uint32_t> inst) {
    if (op == spv::kOpFunctionParameter && inst.size() >= 3) {
        current.params.push_back(inst[2]);
        mod.valueTypes[inst[2]] = inst[1];
    } else if (op == spv::kOpFunctionCall && inst.size() >= 4) {
        mod.callers[inst[3]].push_back(current.id);
        mod.valueTypes[inst[2]] = inst[1];
    } else if ((isAccessChain(op) || isPtrAccessChain(op) || op == spv::kOpBitcast ||
                op == spv::kOpCopyObject || op == spv::kOpPhi || op == spv::kOpSelect) &&
               inst.size() >= 3) {
        mod.valueTypes[inst[2]] = inst[1];
    }
    current.instructions.push_back(inst);
}

ParsedModule parseModule(std::span<const std::uint32_t> words) {
    ParsedModule mod;
    FunctionInfo* current = nullptr;
    spv::forEachInstruction(words, [&](std::uint16_t op, std::span<const std::uint32_t> inst) {
        if (op == spv::kOpFunction && inst.size() >= 3) {
            mod.functionIndex[inst[2]] = mod.functions.size();
            mod.functions.push_back(FunctionInfo{.id = inst[2]});
            current = &mod.functions.back();
        } else if (op == spv::kOpFunctionEnd) {
            current = nullptr;
        } else if (current != nullptr) {
            recordFunctionInst(mod, *current, op, inst);
        } else {
            recordModuleDecl(mod, op, inst);
        }
    });
    return mod;
}

bool joinKind(std::unordered_map<std::uint32_t, PtrKind>& kinds, std::uint32_t id, PtrKind next) {
    if (next == PtrKind::None) {
        return false;
    }
    auto& slot = kinds[id];
    if (static_cast<std::uint8_t>(next) > static_cast<std::uint8_t>(slot)) {
        slot = next;
        return true;
    }
    return false;
}

PtrKind getKind(const std::unordered_map<std::uint32_t, PtrKind>& kinds, std::uint32_t id) {
    const auto it = kinds.find(id);
    return it == kinds.end() ? PtrKind::None : it->second;
}

bool propagateInstruction(const ParsedModule& mod,
                          std::unordered_map<std::uint32_t, PtrKind>& kinds,
                          std::span<const std::uint32_t> inst) {
    const auto op = static_cast<std::uint16_t>(inst[0] & 0xFFFFU);
    if (op == spv::kOpFunctionCall && inst.size() >= 4) {
        const auto fit = mod.functionIndex.find(inst[3]);
        if (fit == mod.functionIndex.end()) {
            return false;
        }
        const FunctionInfo& callee = mod.functions[fit->second];
        const std::size_t argCount = std::min(callee.params.size(), inst.size() - 4);
        bool changed = false;
        for (std::size_t a = 0; a < argCount; ++a) {
            changed = joinKind(kinds, callee.params[a], getKind(kinds, inst[4 + a])) || changed;
        }
        return changed;
    }
    if (inst.size() < 4 || !mod.isPointerWithStorage(inst[1], spv::kStoragePhysicalStorageBuffer)) {
        return false;
    }
    if (isPtrAccessChain(op) && inst.size() >= 5) {
        const PtrKind outKind = getKind(kinds, inst[3]) == PtrKind::None
                                    ? PtrKind::FromPtrAccessChain
                                    : PtrKind::Chained;
        return joinKind(kinds, inst[2], outKind);
    }
    if (isAccessChain(op) || op == spv::kOpBitcast || op == spv::kOpCopyObject) {
        return joinKind(kinds, inst[2], getKind(kinds, inst[3]));
    }
    if (op == spv::kOpPhi) {
        bool changed = false;
        for (std::size_t k = 3; k < inst.size(); k += 2) {
            changed = joinKind(kinds, inst[2], getKind(kinds, inst[k])) || changed;
        }
        return changed;
    }
    if (op == spv::kOpSelect && inst.size() >= 6) {
        const bool c1 = joinKind(kinds, inst[2], getKind(kinds, inst[4]));
        const bool c2 = joinKind(kinds, inst[2], getKind(kinds, inst[5]));
        return c1 || c2;
    }
    return false;
}

void checkMultiEntryMesh(std::string_view moduleName, const ParsedModule& mod,
                         std::vector<std::string>& violations) {
    if (mod.entryPoints.size() <= 1) {
        return;
    }
    const bool hasMeshOrTask = std::ranges::any_of(mod.entryPoints, [](const EntryPoint& ep) {
        return ep.executionModel == spv::kExecutionModelMeshEXT ||
               ep.executionModel == spv::kExecutionModelTaskEXT;
    });
    if (hasMeshOrTask) {
        violations.push_back(
            makeMessage(moduleName, mod.formatAllEntryPoints(),
                        "multi-entry module containing a MeshEXT or TaskEXT stage"));
    }
}

void checkAsDescriptorArrays(std::string_view moduleName, const ParsedModule& mod,
                             std::vector<std::string>& violations) {
    if (mod.asTypes.empty()) {
        return;
    }
    for (const auto& [arrayId, elemType] : mod.arrayTypes) {
        if (containsAsType(mod, elemType)) {
            violations.push_back(makeMessage(moduleName, mod.formatAllEntryPoints(),
                                             "acceleration structure descriptor array type %" +
                                                 std::to_string(arrayId)));
        }
    }
}

void checkChainedPtrStores(std::string_view moduleName, const ParsedModule& mod,
                           std::vector<std::string>& violations) {
    std::unordered_map<std::uint32_t, PtrKind> kinds;
    bool changed = true;
    for (std::size_t iter = 0; changed && iter < 1024; ++iter) {
        changed = false;
        for (const FunctionInfo& fn : mod.functions) {
            for (const auto inst : fn.instructions) {
                changed = propagateInstruction(mod, kinds, inst) || changed;
            }
        }
    }
    for (const FunctionInfo& fn : mod.functions) {
        for (const auto inst : fn.instructions) {
            const auto op = static_cast<std::uint16_t>(inst[0] & 0xFFFFU);
            const std::uint32_t ptr = storePointerOperand(op, inst);
            if (ptr != 0 && getKind(kinds, ptr) == PtrKind::Chained) {
                violations.push_back(
                    makeMessage(moduleName, mod.formatReachingEntryPoints(fn.id),
                                "store through chained PhysicalStorageBuffer OpPtrAccessChain "
                                "pointer %" +
                                    std::to_string(ptr)));
            }
        }
    }
}

std::pair<std::uint32_t, std::uint32_t>
findDynamicPushConstantArray(const ParsedModule& mod, std::span<const std::uint32_t> inst) {
    const auto baseTypeIt = mod.valueTypes.find(inst[3]);
    if (baseTypeIt == mod.valueTypes.end() ||
        !mod.isPointerWithStorage(baseTypeIt->second, spv::kStoragePushConstant)) {
        return {0, 0};
    }
    std::uint32_t currentType = mod.pointerTypes.at(baseTypeIt->second).pointeeType;
    for (std::size_t k = 4; k < inst.size(); ++k) {
        const std::uint32_t idxId = inst[k];
        if (const auto structIt = mod.structTypes.find(currentType);
            structIt != mod.structTypes.end()) {
            const auto cIt = mod.int32Constants.find(idxId);
            if (cIt == mod.int32Constants.end() || cIt->second >= structIt->second.size()) {
                return {0, 0};
            }
            currentType = structIt->second[cIt->second];
        } else if (const auto arrayIt = mod.arrayTypes.find(currentType);
                   arrayIt != mod.arrayTypes.end()) {
            if (!mod.constantIds.contains(idxId)) {
                return {idxId, currentType};
            }
            currentType = arrayIt->second;
        } else if (const auto compIt = mod.compositeElementTypes.find(currentType);
                   compIt != mod.compositeElementTypes.end()) {
            currentType = compIt->second;
        } else {
            return {0, 0};
        }
    }
    return {0, 0};
}

void checkDynamicPushConstantArray(std::string_view moduleName, const ParsedModule& mod,
                                   std::vector<std::string>& violations) {
    for (const FunctionInfo& fn : mod.functions) {
        for (const auto inst : fn.instructions) {
            const auto op = static_cast<std::uint16_t>(inst[0] & 0xFFFFU);
            if (!isAccessChain(op) || inst.size() < 5) {
                continue;
            }
            const auto [idxId, arrayType] = findDynamicPushConstantArray(mod, inst);
            if (idxId != 0) {
                violations.push_back(makeMessage(moduleName, mod.formatReachingEntryPoints(fn.id),
                                                 "dynamic index %" + std::to_string(idxId) +
                                                     " into PushConstant array type %" +
                                                     std::to_string(arrayType)));
            }
        }
    }
}

std::vector<std::string> checkModule(std::string_view moduleName,
                                     std::span<const std::uint32_t> words) {
    const ParsedModule mod = parseModule(words);
    std::vector<std::string> violations;
    checkMultiEntryMesh(moduleName, mod, violations);
    checkAsDescriptorArrays(moduleName, mod, violations);
    checkChainedPtrStores(moduleName, mod, violations);
    checkDynamicPushConstantArray(moduleName, mod, violations);
    return violations;
}

void emit(std::vector<std::uint32_t>& words, std::uint16_t op,
          std::initializer_list<std::uint32_t> operands) {
    words.push_back((static_cast<std::uint32_t>(1 + operands.size()) << 16U) | op);
    words.insert(words.end(), operands.begin(), operands.end());
}

void emitEntryPoint(std::vector<std::uint32_t>& words, std::uint32_t execModel, std::uint32_t fnId,
                    std::string_view name) {
    const std::size_t nameWords = (name.size() + 4) / 4;
    words.push_back((static_cast<std::uint32_t>(3 + nameWords) << 16U) | spv::kOpEntryPoint);
    words.push_back(execModel);
    words.push_back(fnId);
    for (std::size_t i = 0; i < nameWords; ++i) {
        std::uint32_t w = 0;
        for (std::size_t b = 0; b < 4 && ((i * 4) + b) < name.size(); ++b) {
            w |= static_cast<std::uint32_t>(static_cast<unsigned char>(name[(i * 4) + b]))
                 << (b * 8);
        }
        words.push_back(w);
    }
}

std::vector<std::uint32_t> makeHeader() {
    return {spv::kMagic, 0x00010600U, 0, 128, 0};
}

} // namespace

TEST_CASE("Compiled renderer shaders stay free of Intel B580 driver defects (#231)") {
    const std::filesystem::path dir(KAGAMI_SHADER_DIR);
    REQUIRE(std::filesystem::is_directory(dir));
    std::vector<std::filesystem::path> paths;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".spv") {
            paths.push_back(entry.path());
        }
    }
    std::ranges::sort(paths);
    REQUIRE(paths.size() >= 40);
    std::vector<std::string> allViolations;
    for (const auto& path : paths) {
        const auto violations = checkModule(path.filename().string(), spv::readWords(path));
        allViolations.insert(allViolations.end(), violations.begin(), violations.end());
    }
    MESSAGE("Scanned " << paths.size() << " SPIR-V modules in " << dir.string());
    for (const auto& v : allViolations) {
        CAPTURE(v);
        CHECK_MESSAGE(false, v);
    }
    CHECK(allViolations.empty());
}

TEST_CASE("Driver guard rejects multi-entry MeshEXT modules (#231)") {
    auto bad = makeHeader();
    emitEntryPoint(bad, spv::kExecutionModelMeshEXT, 1, "meshMain");
    emitEntryPoint(bad, kExecutionModelFragment, 2, "fragMain");
    const auto badResult = checkModule("bad_mesh.spv", bad);
    REQUIRE(badResult.size() == 1);
    CHECK(badResult[0].find("bad_mesh.spv") != std::string::npos);
    CHECK(badResult[0].find("meshMain") != std::string::npos);
    CHECK(badResult[0].find("MeshEXT") != std::string::npos);
    CHECK(badResult[0].find("#231") != std::string::npos);

    auto good = makeHeader();
    emitEntryPoint(good, spv::kExecutionModelMeshEXT, 1, "meshMain");
    CHECK(checkModule("good_mesh.spv", good).empty());
}

TEST_CASE("Driver guard rejects acceleration structure descriptor arrays (#231)") {
    auto bad = makeHeader();
    emitEntryPoint(bad, kExecutionModelGLCompute, 1, "traceMain");
    emit(bad, spv::kOpTypeAccelerationStructureKHR, {10});
    emit(bad, spv::kOpTypeRuntimeArray, {11, 10});
    const auto badResult = checkModule("bad_as.spv", bad);
    REQUIRE(badResult.size() == 1);
    CHECK(badResult[0].find("bad_as.spv") != std::string::npos);
    CHECK(badResult[0].find("traceMain") != std::string::npos);
    CHECK(badResult[0].find("acceleration structure") != std::string::npos);
    CHECK(badResult[0].find("#231") != std::string::npos);

    auto good = makeHeader();
    emitEntryPoint(good, kExecutionModelGLCompute, 1, "traceMain");
    emit(good, spv::kOpTypeAccelerationStructureKHR, {10});
    CHECK(checkModule("good_as.spv", good).empty());
}

TEST_CASE(
    "Driver guard rejects stores through chained PhysicalStorageBuffer OpPtrAccessChain (#231)") {
    const auto build = [](bool emitStore, bool chained) {
        auto w = makeHeader();
        emitEntryPoint(w, kExecutionModelGLCompute, 1, "pathsMain");
        emit(w, kOpTypeInt, {10, 32, 0});
        emit(w, spv::kOpTypePointer, {11, spv::kStoragePhysicalStorageBuffer, 10});
        emit(w, spv::kOpConstant, {10, 12, 512});
        emit(w, spv::kOpConstant, {10, 13, 0});
        emit(w, spv::kOpFunction, {0, 1, 0, 0});
        emit(w, spv::kOpFunctionParameter, {11, 20});
        emit(w, spv::kOpPtrAccessChain, {11, 21, 20, 12});
        if (chained) {
            emit(w, spv::kOpPtrAccessChain, {11, 22, 21, 13});
        }
        if (emitStore) {
            emit(w, spv::kOpStore, {chained ? 22U : 21U, 13});
        }
        emit(w, spv::kOpFunctionEnd, {});
        return w;
    };

    const auto badResult = checkModule("bad_ptr.spv", build(true, true));
    REQUIRE(badResult.size() == 1);
    CHECK(badResult[0].find("bad_ptr.spv") != std::string::npos);
    CHECK(badResult[0].find("pathsMain") != std::string::npos);
    CHECK(badResult[0].find("OpPtrAccessChain") != std::string::npos);
    CHECK(badResult[0].find("#231") != std::string::npos);

    CHECK(checkModule("good_load_only.spv", build(false, true)).empty());
    CHECK(checkModule("good_root_store.spv", build(true, false)).empty());
}

TEST_CASE("Driver guard rejects dynamic indices into PushConstant arrays (#231)") {
    const auto build = [](std::uint32_t indexId) {
        auto w = makeHeader();
        emitEntryPoint(w, kExecutionModelGLCompute, 1, "shadingMain");
        emit(w, kOpTypeInt, {10, 32, 0});
        emit(w, spv::kOpConstant, {10, 11, 3});
        emit(w, spv::kOpConstant, {10, 12, 0});
        emit(w, spv::kOpTypeArray, {13, 10, 11});
        emit(w, spv::kOpTypeStruct, {14, 13});
        emit(w, spv::kOpTypePointer, {15, spv::kStoragePushConstant, 14});
        emit(w, spv::kOpTypePointer, {16, spv::kStoragePushConstant, 10});
        emit(w, spv::kOpVariable, {15, 17, spv::kStoragePushConstant});
        emit(w, spv::kOpFunction, {0, 1, 0, 0});
        emit(w, spv::kOpAccessChain, {16, 20, 17, 12, indexId});
        emit(w, spv::kOpFunctionEnd, {});
        return w;
    };

    const auto badResult = checkModule("bad_pc.spv", build(99));
    REQUIRE(badResult.size() == 1);
    CHECK(badResult[0].find("bad_pc.spv") != std::string::npos);
    CHECK(badResult[0].find("shadingMain") != std::string::npos);
    CHECK(badResult[0].find("PushConstant") != std::string::npos);
    CHECK(badResult[0].find("#231") != std::string::npos);

    CHECK(checkModule("good_pc.spv", build(12)).empty());
}
