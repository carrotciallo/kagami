// SPDX-License-Identifier: Apache-2.0

#include "../support/spirv_words.hpp"

#include <initializer_list>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace {

using Word = std::uint32_t;

enum Op : Word {
    EntryPoint = 15,
    TypeArray = 28,
    TypeRuntimeArray = 29,
    TypeStruct = 30,
    TypePointer = 32,
    Constant = 43,
    ConstantNull = 46,
    Variable = 59,
    Load = 61,
    Store = 62,
    AccessChain = 65,
    InBoundsAccessChain = 66,
    PtrAccessChain = 67,
    InBoundsPtrAccessChain = 70,
    CopyObject = 83,
    TypeAccelerationStructure = 5341,
};

constexpr Word kPushConstant = 9;
constexpr Word kPhysicalStorageBuffer = 5349;
constexpr Word kMeshNv = 5268;
constexpr Word kMeshExt = 5365;

enum class Pattern { mixedMesh, accelerationArray, dynamicPushArray, chainedPhysicalStore };

const char* description(Pattern pattern) {
    switch (pattern) {
    case Pattern::mixedMesh:
        return "mesh and another execution stage share a module";
    case Pattern::accelerationArray:
        return "array of acceleration structures";
    case Pattern::dynamicPushArray:
        return "dynamic index into a push-constant array";
    case Pattern::chainedPhysicalStore:
        return "store through chained physical-buffer pointer arithmetic";
    }
    return "";
}

struct Findings {
    std::vector<std::string> entries;
    std::vector<Pattern> patterns;
};

Findings inspect(const std::vector<Word>& words) {
    Findings result;
    bool mesh = false;
    bool otherStage = false;
    std::unordered_map<Word, std::span<const Word>> arrays;
    std::unordered_map<Word, std::span<const Word>> structures;
    std::unordered_map<Word, Word> pushPointers;
    std::unordered_map<Word, Word> pushValues;
    std::unordered_map<Word, Word> constants;
    std::unordered_set<Word> accelerationTypes;
    std::unordered_set<Word> physicalPointers;
    std::unordered_set<Word> offsetPointers;
    std::unordered_set<Word> chainedPointers;
    bool chainedStore = false;
    for (std::size_t i = 5; i < words.size();) {
        const std::size_t count = words[i] >> 16U;
        const Word op = words[i] & 0xFFFFU;
        REQUIRE(count > 0);
        REQUIRE(count <= words.size() - i);
        const auto args = std::span(words).subspan(i + 1, count - 1);
        i += count;
        switch (op) {
        case EntryPoint: {
            REQUIRE(args.size() >= 3);
            const bool isMesh = args[0] == kMeshExt || args[0] == kMeshNv;
            mesh |= isMesh;
            otherStage |= !isMesh;
            result.entries.push_back(kagami::test::spirv::literalString(words, i - count + 3, i));
            break;
        }
        case TypeArray:
        case TypeRuntimeArray:
            REQUIRE(args.size() >= 2);
            arrays.emplace(args[0], args.subspan(1));
            break;
        case TypeStruct:
            REQUIRE(!args.empty());
            structures.emplace(args[0], args.subspan(1));
            break;
        case TypeAccelerationStructure:
            REQUIRE(!args.empty());
            accelerationTypes.insert(args[0]);
            break;
        case TypePointer:
            REQUIRE(args.size() >= 3);
            if (args[1] == kPushConstant) {
                pushPointers.emplace(args[0], args[2]);
            } else if (args[1] == kPhysicalStorageBuffer) {
                physicalPointers.insert(args[0]);
            }
            break;
        case Constant:
        case ConstantNull:
            REQUIRE(args.size() >= (op == Constant ? 3U : 2U));
            constants.emplace(args[1], op == Constant ? args[2] : 0U);
            break;
        case AccessChain:
        case InBoundsAccessChain:
        case PtrAccessChain:
        case InBoundsPtrAccessChain: {
            REQUIRE(args.size() >= 3);
            const bool ptrChain = op == PtrAccessChain || op == InBoundsPtrAccessChain;
            REQUIRE(args.size() >= (ptrChain ? 4U : 3U));
            if (physicalPointers.contains(args[0])) {
                if (chainedPointers.contains(args[2]) ||
                    (ptrChain && offsetPointers.contains(args[2]))) {
                    chainedPointers.insert(args[1]);
                }
                if (ptrChain || offsetPointers.contains(args[2])) {
                    offsetPointers.insert(args[1]);
                }
            }
            const auto pointer = pushPointers.find(args[0]);
            if (pointer == pushPointers.end()) {
                break;
            }
            // The result pointer describes the final pointee. The base's pointer type
            // supplies the aggregate traversed by this instruction.
            const auto base = pushValues.find(args[2]);
            if (base == pushValues.end()) {
                break;
            }
            Word type = base->second;
            for (Word index : args.subspan(ptrChain ? 4U : 3U)) {
                const auto constant = constants.find(index);
                if (const auto array = arrays.find(type); array != arrays.end()) {
                    if (constant == constants.end()) {
                        result.patterns.push_back(Pattern::dynamicPushArray);
                        break;
                    }
                    type = array->second.front();
                } else if (const auto structure = structures.find(type);
                           structure != structures.end()) {
                    REQUIRE(constant != constants.end());
                    REQUIRE(constant->second < structure->second.size());
                    type = structure->second[constant->second];
                } else {
                    break;
                }
            }
            pushValues.emplace(args[1], pointer->second);
            break;
        }
        case CopyObject:
            REQUIRE(args.size() >= 3);
            if (offsetPointers.contains(args[2])) {
                offsetPointers.insert(args[1]);
            }
            if (chainedPointers.contains(args[2])) {
                chainedPointers.insert(args[1]);
            }
            break;
        case Store:
            REQUIRE(args.size() >= 2);
            chainedStore |= chainedPointers.contains(args[0]);
            break;
        case Variable: {
            REQUIRE(args.size() >= 3);
            if (const auto pointer = pushPointers.find(args[0]); pointer != pushPointers.end()) {
                pushValues.emplace(args[1], pointer->second);
            }
            break;
        }
        default:
            break;
        }
    }
    if (chainedStore) {
        result.patterns.push_back(Pattern::chainedPhysicalStore);
    }
    if (mesh && otherStage) {
        result.patterns.push_back(Pattern::mixedMesh);
    }
    for (const auto& [id, operands] : arrays) {
        if (accelerationTypes.contains(operands.front())) {
            result.patterns.push_back(Pattern::accelerationArray);
            break;
        }
    }
    return result;
}

std::vector<Word> module(std::initializer_list<std::initializer_list<Word>> instructions) {
    std::vector<Word> words{kagami::test::spirv::kMagic, 0x00010600, 0, 32, 0};
    for (const auto& instruction : instructions) {
        words.push_back((static_cast<Word>(instruction.size()) << 16U) | *instruction.begin());
        words.insert(words.end(), instruction.begin() + 1, instruction.end());
    }
    return words;
}

} // namespace

TEST_CASE("Intel Windows SPIR-V guard rejects the three original patterns") {
    CHECK(inspect(module({{EntryPoint, kMeshExt, 1, 0}, {EntryPoint, 5, 2, 0}})).patterns ==
          std::vector{Pattern::mixedMesh});
    CHECK(inspect(module({{EntryPoint, kMeshExt, 1, 0}})).patterns.empty());
    CHECK(inspect(module({{TypeAccelerationStructure, 1}, {TypeRuntimeArray, 2, 1}})).patterns ==
          std::vector{Pattern::accelerationArray});
    CHECK(inspect(module({{TypeAccelerationStructure, 1}})).patterns.empty());

    for (const Word element : {8U, 9U}) {
        const auto words = module({{Constant, 1, 8, 0},
                                   {TypeArray, 2, 1, 8},
                                   {TypeStruct, 3, 2},
                                   {TypePointer, 4, kPushConstant, 3},
                                   {TypePointer, 5, kPushConstant, 1},
                                   {Variable, 4, 6, kPushConstant},
                                   {AccessChain, 5, 7, 6, 8, element}});
        const auto expected =
            element == 8 ? std::vector<Pattern>{} : std::vector{Pattern::dynamicPushArray};
        CHECK(inspect(words).patterns == expected);
    }
}

TEST_CASE("Intel Windows SPIR-V guard distinguishes chained physical loads from stores") {
    const auto words = [](bool store, Word storeTarget) {
        auto instructions = module({{TypePointer, 1, kPhysicalStorageBuffer, 2},
                                    {PtrAccessChain, 1, 4, 3, 20},
                                    {InBoundsPtrAccessChain, 1, 5, 4, 21},
                                    {AccessChain, 1, 6, 5, 22},
                                    {CopyObject, 1, 7, 6}});
        if (store) {
            instructions.insert(instructions.end(), {(3U << 16U) | Store, storeTarget, 23});
        } else {
            instructions.insert(instructions.end(), {(4U << 16U) | Load, 2, 8, 7});
        }
        return instructions;
    };
    CHECK(inspect(words(true, 7)).patterns == std::vector{Pattern::chainedPhysicalStore});
    CHECK(inspect(words(true, 4)).patterns.empty());
    CHECK(inspect(words(false, 0)).patterns.empty());
}

TEST_CASE("Compiled renderer SPIR-V avoids Intel Windows driver failures from #231") {
    std::size_t modules = 0;
    for (const auto& entry : std::filesystem::directory_iterator(KAGAMI_SHADER_DIR)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".spv") {
            continue;
        }
        ++modules;
        const auto result = inspect(kagami::test::spirv::readWords(entry.path()));
        std::string entries;
        for (const auto& name : result.entries) {
            entries += " " + name;
        }
        for (const Pattern pattern : result.patterns) {
            FAIL_CHECK((entry.path().filename().string() + " entry points:" + entries + ": " +
                        description(pattern) + " (#231)"));
        }
    }
    CHECK(modules > 0);
}
