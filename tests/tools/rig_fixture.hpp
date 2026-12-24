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

} // namespace kagami::test
