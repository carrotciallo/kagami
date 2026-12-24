// SPDX-License-Identifier: Apache-2.0
#pragma once

// A small animated GLB: a skinned quad on two joints, a mesh carried by a moving joint and a
// static mesh.

#include "cooker_fixtures.hpp"

#include <kagami/core/binary_io.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::test {

/// The parts of the document that tests vary.
struct RigGlb {
    std::string_view interpolation = "LINEAR";
    std::string_view clipName = "bend";
    bool morph = false;                       ///< The clip moves a morph target of the prop.
    bool walk = false;                        ///< The clip moves the root 4 m along x instead.
    std::string_view attributes;              ///< Extra attributes of the skinned primitive.
    std::array<float, 4> weights{1, 0, 0, 0}; ///< Of the two lower vertices.
};

/// Nodes: 0 armature (scale 0.5, translation y 1) > 1 root > 2 tip (translation y 1) > 4 prop
/// (triangle, translation y 0.5); 3 body (skinned quad, a translation that glTF ignores);
/// 5 still (triangle, translation z 3). The skin holds the joints tip and root, in this order.
/// The clip turns the tip about z from 0 to 90 degrees at 1 s and back at 2 s.
[[nodiscard]] inline std::vector<std::byte> rigGlb(const RigGlb& options = {}) {
    BinaryWriter bin;
    std::string views;
    std::string accessors;
    int count = 0;
    const auto accessor = [&](std::span<const std::byte> bytes, int component, int elements,
                              std::string_view type, std::string_view extra = "") {
        const std::string_view comma = count > 0 ? "," : "";
        views += std::format(R"({}{{"buffer":0,"byteOffset":{},"byteLength":{}}})", comma,
                             bin.size(), bytes.size());
        accessors +=
            std::format(R"({}{{"bufferView":{},"componentType":{},"count":{},"type":"{}"{}}})",
                        comma, count, component, elements, type, extra);
        bin.bytes(bytes);
        while (bin.size() % 4 != 0) {
            bin.u8(0);
        }
        return count++;
    };
    const auto floats = [&](std::vector<float> values, int width, std::string_view extra = "") {
        constexpr std::array<std::string_view, 5> kTypes{"", "SCALAR", "", "VEC3", "VEC4"};
        const std::string_view type =
            width == 16 ? "MAT4" : kTypes.at(static_cast<std::size_t>(width));
        return accessor(std::as_bytes(std::span(values)), 5126,
                        static_cast<int>(values.size()) / width, type, extra);
    };
    const auto& w = options.weights;
    const int quad =
        floats({0, 0, 0, 1, 0, 0, 0, 2, 0, 1, 2, 0}, 3, R"(,"min":[0,0,0],"max":[1,2,0])");
    const int normals = floats({0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1}, 3);
    const int weights =
        floats({w[0], w[1], w[2], w[3], w[0], w[1], w[2], w[3], 1, 0, 0, 0, 0.5F, 0.5F, 0, 0}, 4);
    // The lower vertices follow the root (skin joint 1), the upper ones the tip (skin joint 0).
    const std::array<std::uint8_t, 16> joints{1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0};
    const int joint = accessor(std::as_bytes(std::span(joints)), 5121, 4, "VEC4");
    const std::array<std::uint32_t, 6> indices{0, 1, 2, 2, 1, 3};
    const int index = accessor(std::as_bytes(std::span(indices)), 5125, 6, "SCALAR");
    const int bind = floats({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -1, 0, 1,  // tip
                             1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0,  0, 1}, // root
                            16);
    const bool cubic = options.interpolation == "CUBICSPLINE";
    const int times = floats({0, 1, 2}, 1, R"(,"min":[0],"max":[2])");
    constexpr float kHalf = 0.70710678F;
    const int turns = cubic ? floats({0, 0, 0, 0, 0, 0, 0,     1,     0, 0, 0, 0, //
                                      0, 0, 0, 0, 0, 0, kHalf, kHalf, 0, 0, 0, 0, //
                                      0, 0, 0, 0, 0, 0, 0,     1,     0, 0, 0, 0},
                                     4)
                            : floats({0, 0, 0, 1, 0, 0, kHalf, kHalf, 0, 0, 0, 1}, 4);
    const int holdTime = floats({0}, 1, R"(,"min":[0],"max":[0])");
    int hold = holdTime;
    std::string_view path = "weights";
    if (!options.morph) {
        hold = options.walk ? floats({0, 0, 0, 2, 0, 0, 4, 0, 0}, 3) : floats({0, 0, 0, 1}, 4);
        path = options.walk ? "translation" : "rotation";
    }

    std::string json = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,3,5]}],)";
    json += R"("nodes":[{"name":"armature","children":[1],"scale":[0.5,0.5,0.5],)"
            R"("translation":[0,1,0]},{"name":"root","children":[2]},)"
            R"({"name":"tip","children":[4],"translation":[0,1,0]},)"
            R"({"name":"body","mesh":0,"skin":0,"translation":[100,0,0]},)"
            R"({"name":"prop","mesh":1,"translation":[0,0.5,0]},)"
            R"({"name":"still","mesh":1,"translation":[0,0,3]}],)";
    json += std::format(R"("meshes":[{{"primitives":[{{"attributes":{{"POSITION":{},"NORMAL":{},)"
                        R"("JOINTS_0":{},"WEIGHTS_0":{}{}}},"indices":{}}}]}},)",
                        quad, normals, joint, weights, options.attributes, index);
    json +=
        std::format(R"({{"primitives":[{{"attributes":{{"POSITION":{},"NORMAL":{}}},)"
                    R"("indices":{}{}}}]}}],)",
                    quad, normals, index,
                    options.morph ? std::format(R"(,"targets":[{{"POSITION":{}}}])", quad) : "");
    json += std::format(R"("skins":[{{"joints":[2,1],"inverseBindMatrices":{}}}],)", bind);
    json += std::format(
        R"("animations":[{{"name":"{}","samplers":[{{"input":{},"output":{},"interpolation":"{}"}},)"
        R"({{"input":{},"output":{}}}],)"
        R"("channels":[{{"sampler":0,"target":{{"node":2,"path":"rotation"}}}},)"
        R"({{"sampler":1,"target":{{"node":{},"path":"{}"}}}}]}}],)",
        options.clipName, times, turns, options.interpolation, options.walk ? times : holdTime,
        hold, options.morph ? 4 : 1, path);
    json += std::format(R"("buffers":[{{"byteLength":{}}}],"bufferViews":[{}],"accessors":[{}]}})",
                        bin.size(), views, accessors);
    return glbOf(std::move(json), bin.view());
}

/// Hips at 1 m with two legs, each a thigh, a shin and a foot whose joint is 0.08 m over y = 0, and
/// a triangle on the feet. The knees are bent forward, to -Z. The skin has the joints hips, thighL,
/// shinL, footL, thighR, shinR and footR with identities at bind, so its palette is their pose.
[[nodiscard]] inline std::vector<std::byte> legsGlb() {
    BinaryWriter bin;
    for (const float value :
         {-0.12F, 0.0F, 0.0F, 0.12F, 0.0F, 0.0F, 0.0F, 0.0F, -0.3F, // positions
          0.0F,   1.0F, 0.0F, 0.0F,  1.0F, 0.0F, 0.0F, 1.0F, 0.0F,  // normals
          1.0F,   0.0F, 0.0F, 0.0F,  1.0F, 0.0F, 0.0F, 0.0F, 1.0F,  0.0F, 0.0F, 0.0F}) { // weights
        bin.f32(value);
    }
    for (const int value : {3, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0}) { // joints
        bin.u8(static_cast<std::uint8_t>(value));
    }
    std::string json =
        R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,7]}],"nodes":[)"
        R"({"name":"hips","children":[1,4],"translation":[0,1,0]},)";
    for (const auto& [side, x] : {std::pair{'L', -0.12}, std::pair{'R', 0.12}}) {
        const int first = side == 'L' ? 1 : 4;
        json +=
            std::format(R"({{"name":"thigh{0}","children":[{1}],"translation":[{2},-0.05,0]}},)"
                        R"({{"name":"shin{0}","children":[{3}],"translation":[0,-0.43,-0.05]}},)"
                        R"({{"name":"foot{0}","translation":[0,-0.44,0.05]}},)",
                        side, first + 1, x, first + 2);
    }
    json +=
        R"({"name":"skin","mesh":0,"skin":0}],"skins":[{"joints":[0,1,2,3,4,5,6]}],)"
        R"("meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"WEIGHTS_0":2,)"
        R"("JOINTS_0":3}}]}],"accessors":[)"
        R"({"bufferView":0,"componentType":5126,"count":3,"type":"VEC3",)"
        R"("min":[-0.12,0,-0.3],"max":[0.12,0,0]},)"
        R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},)"
        R"({"bufferView":2,"componentType":5126,"count":3,"type":"VEC4"},)"
        R"({"bufferView":3,"componentType":5121,"count":3,"type":"VEC4"}],"bufferViews":[)"
        R"({"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":36},)"
        R"({"buffer":0,"byteOffset":72,"byteLength":48},{"buffer":0,"byteOffset":120,"byteLength":12}],)"
        R"("buffers":[{"byteLength":132}]})";
    return glbOf(std::move(json), bin.view());
}

/// The member of a meta that names the legs of legsGlb().
inline constexpr std::string_view kLegs = R"(, "ik": {"hips": "hips", "chains": {
    "left": {"joints": ["thighL", "shinL", "footL"], "pole": [0, 0, -2], "foot": 0.08},
    "right": {"joints": ["thighR", "shinR", "footR"], "pole": [0, 0, -1], "foot": 0.08}}})";

} // namespace kagami::test
