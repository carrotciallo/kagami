// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared setup for the renderer GPU suites: procedural meshes, a renderer bound to the test
// device, and a one-call frame helper.

#include "gpu_test_support.hpp"

#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace kagami::test {

struct MeshBuffers {
    std::vector<gpu::MeshVertex> vertices;
    std::vector<std::uint32_t> indices;
};

/// Quad of side `size` centred in the XY plane, facing +Z (counter-clockwise seen from +Z).
inline MeshBuffers makeQuad(float size = 1.0F) {
    MeshBuffers m;
    const std::array<std::array<float, 2>, 4> corners{
        {{-0.5F, -0.5F}, {0.5F, -0.5F}, {0.5F, 0.5F}, {-0.5F, 0.5F}}};
    for (const auto& c : corners) {
        m.vertices.push_back(gpu::MeshVertex{.position = {c[0] * size, c[1] * size, 0.0F},
                                             .normal = {0.0F, 0.0F, 1.0F},
                                             .tangent = {1.0F, 0.0F, 0.0F, 1.0F},
                                             .uv = {c[0] + 0.5F, 0.5F - c[1]}});
    }
    m.indices = {0, 1, 2, 0, 2, 3};
    return m;
}

/// UV sphere of radius 1 with outward counter-clockwise faces.
inline MeshBuffers makeSphere(std::uint32_t rings, std::uint32_t segments) {
    MeshBuffers m;
    for (std::uint32_t r = 0; r <= rings; ++r) {
        const float theta = kPi * static_cast<float>(r) / static_cast<float>(rings);
        for (std::uint32_t s = 0; s <= segments; ++s) {
            const float phi = 2.0F * kPi * static_cast<float>(s) / static_cast<float>(segments);
            const Vec3 n{std::sin(theta) * std::cos(phi), std::cos(theta),
                         -std::sin(theta) * std::sin(phi)};
            m.vertices.push_back(
                gpu::MeshVertex{.position = {n.x, n.y, n.z},
                                .normal = {n.x, n.y, n.z},
                                .tangent = {-std::sin(phi), 0.0F, -std::cos(phi), 1.0F},
                                .uv = {static_cast<float>(s) / static_cast<float>(segments),
                                       static_cast<float>(r) / static_cast<float>(rings)}});
        }
    }
    const std::uint32_t stride = segments + 1;
    for (std::uint32_t r = 0; r < rings; ++r) {
        for (std::uint32_t s = 0; s < segments; ++s) {
            const std::uint32_t a = (r * stride) + s;
            const std::uint32_t b = a + stride;
            // Each polar cell has only one triangle with nonzero area.
            if (r != 0) {
                m.indices.insert(m.indices.end(), {a, b, a + 1});
            }
            if (r + 1 != rings) {
                m.indices.insert(m.indices.end(), {a + 1, b, b + 1});
            }
        }
    }
    return m;
}

/// Axis-aligned unit cube centered at the origin with outward counter-clockwise faces.
inline MeshBuffers makeBox() {
    MeshBuffers m;
    // Each face: normal, then the in-plane axes u and v with u x v = normal.
    const std::array<std::array<Vec3, 3>, 6> faces{{
        {{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}},
        {{{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}}},
        {{{0, 1, 0}, {1, 0, 0}, {0, 0, -1}}},
        {{{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}},
        {{{0, 0, 1}, {1, 0, 0}, {0, 1, 0}}},
        {{{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}}},
    }};
    for (const auto& [n, u, v] : faces) {
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        const std::array<std::array<float, 2>, 4> corners{
            {{-0.5F, -0.5F}, {0.5F, -0.5F}, {0.5F, 0.5F}, {-0.5F, 0.5F}}};
        for (const auto& c : corners) {
            const Vec3 p{(0.5F * n.x) + (c[0] * u.x) + (c[1] * v.x),
                         (0.5F * n.y) + (c[0] * u.y) + (c[1] * v.y),
                         (0.5F * n.z) + (c[0] * u.z) + (c[1] * v.z)};
            m.vertices.push_back(gpu::MeshVertex{.position = {p.x, p.y, p.z},
                                                 .normal = {n.x, n.y, n.z},
                                                 .tangent = {u.x, u.y, u.z, 1.0F},
                                                 .uv = {c[0] + 0.5F, 0.5F - c[1]}});
        }
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    return m;
}

struct RendererFixture {
    explicit RendererFixture(
        rhi::DeviceDesc deviceDesc = {},
        renderer::RendererDesc rendererDesc = {.shaderDirectory = KAGAMI_SHADER_DIR})
        : device(createDevice(deviceDesc)),
          renderer(value(renderer::Renderer::create(*device, rendererDesc), "Renderer::create")) {}

    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;

    [[nodiscard]] renderer::MeshId addMesh(const MeshBuffers& mesh,
                                           std::span<const gpu::SkinInfluence> influences = {},
                                           bool mayEmit = true) const {
        const runtime::MeshletSet meshlets = runtime::buildMeshlets(mesh.vertices, mesh.indices);
        return value(renderer->addMesh({.vertices = mesh.vertices,
                                        .indices = mesh.indices,
                                        .meshlets = meshlets.meshlets,
                                        .meshletVertices = meshlets.vertices,
                                        .meshletTriangles = meshlets.triangles,
                                        .influences = influences,
                                        .mayEmit = mayEmit}),
                     "addMesh");
    }
    [[nodiscard]] renderer::MaterialId addMaterial(const renderer::MaterialDesc& material) const {
        return value(renderer->addMaterial(material), "addMaterial");
    }

    /// Renders `frames` frames into `target` (readbacks only on the last) and returns them.
    [[nodiscard]] renderer::FrameReadback render(renderer::FrameDesc frame,
                                                 renderer::FrameTarget target,
                                                 std::uint32_t frames = 1) const {
        const renderer::Readback readbacks = target.readbacks;
        for (std::uint32_t i = 0; i < frames; ++i) {
            unwrap(device->beginFrame(), "beginFrame");
            frame.frameIndex = i;
            frame.resetHistory = i == 0;
            target.readbacks = i + 1 == frames ? readbacks : renderer::Readback::None;
            unwrap(renderer->renderFrame(frame, target), "renderFrame");
        }
        return value(renderer->readback(), "readback");
    }

    ~RendererFixture() {
        renderer.reset();
        // A failed readback can already be unwinding a fatal doctest assertion. Report
        // teardown failures without throwing a second exception from this destructor.
        if (const auto idle = device->waitIdle(); !idle) {
            FAIL_CHECK("waitIdle: " << idle.error().message);
        }
        requireCleanValidation(*device);
    }
    RendererFixture(const RendererFixture&) = delete;
    RendererFixture& operator=(const RendererFixture&) = delete;
    RendererFixture(RendererFixture&&) = delete;
    RendererFixture& operator=(RendererFixture&&) = delete;
};

/// An IEEE binary16 value.
[[nodiscard]] inline double halfToDouble(std::uint16_t h) {
    const std::uint32_t bits = h;
    const auto exponent = static_cast<int>((bits >> 10U) & 0x1FU);
    const auto mantissa = static_cast<int>(bits & 0x3FFU);
    const double sign = (bits & 0x8000U) != 0 ? -1.0 : 1.0;
    if (exponent == 0) {
        return sign * std::ldexp(mantissa, -24);
    }
    return sign * std::ldexp(1024 + mantissa, exponent - 25);
}

/// The encoded display pixel (x, y) of an SDR (8-bit) or HDR10 (10-bit) readback.
[[nodiscard]] inline std::array<int, 3> displayCode(const renderer::FrameReadback& r,
                                                    std::uint32_t x, std::uint32_t y) {
    const std::uint32_t word = r.display[(std::size_t{y} * r.width) + x];
    if (r.encoding == rhi::DisplayEncoding::Hdr10) {
        return {static_cast<int>(word & 0x3FFU), static_cast<int>((word >> 10U) & 0x3FFU),
                static_cast<int>((word >> 20U) & 0x3FFU)};
    }
    return {static_cast<int>(word & 0xFFU), static_cast<int>((word >> 8U) & 0xFFU),
            static_cast<int>((word >> 16U) & 0xFFU)};
}

/// ST.2084 EOTF: 10-bit code -> cd/m^2.
[[nodiscard]] inline double pqDecode(int code) {
    constexpr double kM1 = 2610.0 / 16384.0;
    constexpr double kM2 = 2523.0 / 4096.0 * 128.0;
    constexpr double kC1 = 3424.0 / 4096.0;
    constexpr double kC2 = 2413.0 / 4096.0 * 32.0;
    constexpr double kC3 = 2392.0 / 4096.0 * 32.0;
    const double e = std::pow(static_cast<double>(code) / 1023.0, 1.0 / kM2);
    return 10000.0 * std::pow(std::max(e - kC1, 0.0) / (kC2 - (kC3 * e)), 1.0 / kM1);
}

/// ST.2084 inverse EOTF: cd/m^2 -> 10-bit code.
[[nodiscard]] inline int pqEncode(double nits) {
    constexpr double kM1 = 2610.0 / 16384.0;
    constexpr double kM2 = 2523.0 / 4096.0 * 128.0;
    constexpr double kC1 = 3424.0 / 4096.0;
    constexpr double kC2 = 2413.0 / 4096.0 * 32.0;
    constexpr double kC3 = 2392.0 / 4096.0 * 32.0;
    const double y = std::pow(std::max(nits, 0.0) / 10000.0, kM1);
    return static_cast<int>(
        std::lround(1023.0 * std::pow((kC1 + (kC2 * y)) / (1.0 + (kC3 * y)), kM2)));
}

/// Linear [0, 1] -> 8-bit sRGB code.
[[nodiscard]] inline int srgbEncode(double linear) {
    const double v = std::clamp(linear, 0.0, 1.0);
    const double encoded = v <= 0.0031308 ? 12.92 * v : (1.055 * std::pow(v, 1.0 / 2.4)) - 0.055;
    return static_cast<int>(std::lround(255.0 * encoded));
}

/// Channel c (0..2) of an scRGB (RGBA16F) display pixel.
[[nodiscard]] inline double scrgbAt(const renderer::FrameReadback& r, std::uint32_t x,
                                    std::uint32_t y, std::size_t c) {
    const std::size_t word = (((std::size_t{y} * r.width) + x) * 2) + (c / 2);
    const auto bits = static_cast<std::uint16_t>(r.display.at(word) >> ((c % 2) * 16));
    return halfToDouble(bits);
}

/// Camera at `position` looking down -Z.
inline renderer::CameraDesc cameraAt(Vec3d position, float verticalFov = 1.0F) {
    return renderer::CameraDesc{.position = position, .verticalFov = verticalFov};
}

inline renderer::Placement placeAt(Vec3d position, Vec3 scale = {1.0F, 1.0F, 1.0F},
                                   Quat rotation = {}) {
    return renderer::Placement{.position = position, .rotation = rotation, .scale = scale};
}

/// Pixels of `r` (radiance read back at `extent`) whose luminance exceeds 4x the median of their
/// 5x5 neighborhood plus 0.05 nits: fireflies.
inline std::uint32_t countFireflies(const renderer::FrameReadback& r, platform::Extent extent) {
    const auto width = static_cast<std::int64_t>(extent.width);
    const auto height = static_cast<std::int64_t>(extent.height);
    const auto luminanceAt = [&](std::int64_t x, std::int64_t y) {
        const auto i =
            static_cast<std::size_t>(((std::clamp<std::int64_t>(y, 0, height - 1) * width) +
                                      std::clamp<std::int64_t>(x, 0, width - 1)) *
                                     4);
        return (0.2627 * r.radiance[i]) + (0.678 * r.radiance[i + 1]) +
               (0.0593 * r.radiance[i + 2]);
    };
    std::uint32_t fireflies = 0;
    for (std::int64_t y = 0; y < height; ++y) {
        for (std::int64_t x = 0; x < width; ++x) {
            std::array<double, 25> window{};
            for (std::size_t k = 0; k < window.size(); ++k) {
                window.at(k) = luminanceAt(x + static_cast<std::int64_t>(k % 5) - 2,
                                           y + static_cast<std::int64_t>(k / 5) - 2);
            }
            std::ranges::sort(window);
            if (luminanceAt(x, y) > (4.0 * window[12]) + 0.05) {
                ++fireflies;
            }
        }
    }
    return fireflies;
}

/// An sRGB RGBA8 image of `size` x `size` texels whose alpha is `coverage(u, v)` at each texel
/// center, with a constant `color`.
[[nodiscard]] inline renderer::ImageId uploadAlpha(const RendererFixture& f, std::uint32_t size,
                                                   std::array<std::uint8_t, 3> color,
                                                   const auto& coverage) {
    std::vector<std::byte> rgba;
    rgba.reserve(std::size_t{size} * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const double u = (x + 0.5) / size;
            const double v = (y + 0.5) / size;
            const auto alpha = static_cast<std::uint8_t>(coverage(u, v) ? 255 : 0);
            for (const std::uint8_t c : {color[0], color[1], color[2], alpha}) {
                rgba.push_back(std::byte{c});
            }
        }
    }
    const std::vector<std::vector<std::byte>> mips{rgba};
    return value(f.renderer->addImage({.width = size,
                                       .height = size,
                                       .format = rhi::Format::Rgba8Srgb,
                                       .mips = mips,
                                       .name = "alpha"}),
                 "addImage");
}

} // namespace kagami::test
