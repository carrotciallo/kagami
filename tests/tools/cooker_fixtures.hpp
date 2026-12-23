// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared fixtures of the cooker tests: source files, a one-triangle GLB and a full cook.

#include "cooker.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/manifest.hpp>

#include <doctest/doctest.h>
#include <stb_image_write.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::test {

inline void writeText(const std::filesystem::path& path, std::string_view text) {
    std::filesystem::create_directories(path.parent_path());
    REQUIRE(platform::writeFileAtomic(path, std::as_bytes(std::span(text.data(), text.size())))
                .has_value());
}

[[nodiscard]] inline std::vector<std::byte> pngOf(std::uint32_t size) {
    std::vector<std::uint8_t> rgba(std::size_t{size} * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const std::size_t i = ((std::size_t{y} * size) + x) * 4;
            rgba[i] = static_cast<std::uint8_t>(x * 255 / (size - 1));
            rgba[i + 1] = static_cast<std::uint8_t>(y * 255 / (size - 1));
            rgba[i + 2] = 128;
            rgba[i + 3] = 255;
        }
    }
    std::vector<std::byte> png;
    const auto sink = [](void* context, void* data, int length) {
        auto* out = static_cast<std::vector<std::byte>*>(context);
        const std::span bytes(static_cast<const std::byte*>(data),
                              static_cast<std::size_t>(length));
        out->insert(out->end(), bytes.begin(), bytes.end());
    };
    const int side = static_cast<int>(size);
    const int stride = static_cast<int>(size * 4);
    REQUIRE(stbi_write_png_to_func(sink, &png, side, side, 4, rgba.data(), stride) != 0);
    return png;
}

/// A GLB of the glTF document `json` and its buffer 0.
[[nodiscard]] inline std::vector<std::byte> glbOf(std::string json,
                                                  std::span<const std::byte> bin) {
    while (json.size() % 4 != 0) {
        json.push_back(' ');
    }
    BinaryWriter glb;
    glb.u32(0x46546C67); // "glTF"
    glb.u32(2);
    glb.u32(static_cast<std::uint32_t>(12 + 8 + json.size() + 8 + bin.size()));
    glb.u32(static_cast<std::uint32_t>(json.size()));
    glb.u32(0x4E4F534A); // "JSON"
    glb.bytes(std::as_bytes(std::span(json.data(), json.size())));
    glb.u32(static_cast<std::uint32_t>(bin.size()));
    glb.u32(0x004E4942); // "BIN\0"
    glb.bytes(bin);
    return glb.take();
}

/// A one-triangle GLB with one material and embedded geometry.
constexpr std::string_view kDefaultMaterial =
    R"({"pbrMetallicRoughness":{"baseColorFactor":[1,0,0,1],"metallicFactor":0.5,)"
    R"("roughnessFactor":0.25}})";

/// Three vertices indexed by `indices` (one triangle by default); `material` is the JSON of
/// materials[0], `extra` adds top-level members. A non-empty `png` becomes textures[0].
[[nodiscard]] inline std::vector<std::byte>
triangleGlb(std::string_view material = kDefaultMaterial, std::string_view extra = {},
            std::span<const std::uint32_t> indices = std::array<std::uint32_t, 3>{0, 1, 2},
            std::span<const std::byte> png = {}) {
    BinaryWriter bin;
    for (const float v : {0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 0.0F, 2.0F, 0.0F}) { // POSITION
        bin.f32(v);
    }
    for (int i = 0; i < 3; ++i) { // NORMAL
        bin.f32(0.0F);
        bin.f32(0.0F);
        bin.f32(1.0F);
    }
    for (const std::uint32_t index : indices) {
        bin.u32(index);
    }
    const std::size_t indexBytes = indices.size() * 4;
    bin.bytes(png);
    while (bin.size() % 4 != 0) { // GLB chunks are 4-byte aligned.
        bin.u8(0);
    }
    std::string json = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],)";
    json += extra;
    if (!png.empty()) {
        json += R"("images":[{"bufferView":3,"mimeType":"image/png"}],"textures":[{"source":0}],)";
    }
    json += R"("nodes":[{"mesh":0,"translation":[0,1,0]}],)"
            R"("meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1},)"
            R"("indices":2,"material":0}]}],"materials":[)";
    json += material;
    json += std::format(R"(],"buffers":[{{"byteLength":{}}}],)", bin.size());
    json += R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},)"
            R"({"buffer":0,"byteOffset":36,"byteLength":36},)";
    json += std::format(R"({{"buffer":0,"byteOffset":72,"byteLength":{}}})", indexBytes);
    if (!png.empty()) {
        json += std::format(R"(,{{"buffer":0,"byteOffset":{},"byteLength":{}}})", 72 + indexBytes,
                            png.size());
    }
    json += "],";
    json += R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3",)"
            R"("min":[0,0,0],"max":[1,2,0]},)"
            R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},)";
    json += std::format(R"({{"bufferView":2,"componentType":5125,"count":{},"type":"SCALAR"}}]}})",
                        indices.size());
    return glbOf(std::move(json), bin.view());
}

[[nodiscard]] inline runtime::Manifest readManifestAt(const std::filesystem::path& out) {
    auto bytes = platform::readFile(out / "manifest.bin");
    REQUIRE(bytes.has_value());
    auto manifest = runtime::readManifest(*bytes);
    REQUIRE(manifest.has_value());
    return std::move(*manifest);
}

/// The bytes of the artifact `guid` in the cook output `out`.
[[nodiscard]] inline std::vector<std::byte> artifactOf(const std::filesystem::path& out,
                                                       const Guid& guid) {
    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* entry = manifest.find(guid);
    REQUIRE(entry != nullptr);
    auto bytes = platform::readFile(out / runtime::Manifest::pathOf(*entry));
    REQUIRE(bytes.has_value());
    return std::move(*bytes);
}

/// The cooked .kmodel `model` in the cook output `out`.
[[nodiscard]] inline runtime::CookedModel cookedModel(const std::filesystem::path& out,
                                                      const Guid& model) {
    auto cooked = runtime::readCookedModel(artifactOf(out, model));
    REQUIRE(cooked.has_value());
    return std::move(*cooked);
}

[[nodiscard]] inline cooker::CookStats cook(const std::filesystem::path& source,
                                            const std::filesystem::path& out) {
    auto cooker = cooker::Cooker::open({.sourceRoot = source, .outDir = out});
    REQUIRE(cooker.has_value());
    auto stats = cooker->cookAll();
    REQUIRE(stats.has_value());
    return *stats;
}

} // namespace kagami::test
