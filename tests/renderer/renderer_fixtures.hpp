// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared setup for the renderer GPU suites: procedural meshes, a renderer bound to the test
// device, and a one-call frame helper.

#include "gpu_test_support.hpp"

#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace kagami::test {

struct MeshBuffers {
    std::vector<gpu::MeshVertex> vertices;
    std::vector<std::uint32_t> indices;
};

/// Unit quad in the XY plane facing +Z (counter-clockwise seen from +Z).
inline MeshBuffers makeQuad() {
    MeshBuffers m;
    const std::array<std::array<float, 2>, 4> corners{
        {{-0.5F, -0.5F}, {0.5F, -0.5F}, {0.5F, 0.5F}, {-0.5F, 0.5F}}};
    for (const auto& c : corners) {
        m.vertices.push_back(gpu::MeshVertex{.position = {c[0], c[1], 0.0F},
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

struct RendererFixture {
    std::unique_ptr<rhi::Device> device = createDevice();
    std::unique_ptr<renderer::Renderer> renderer =
        value(renderer::Renderer::create(*device, {.shaderDirectory = KAGAMI_SHADER_DIR}),
              "Renderer::create");

    [[nodiscard]] renderer::MeshId addMesh(const MeshBuffers& mesh) const {
        const runtime::MeshletSet meshlets = runtime::buildMeshlets(mesh.vertices, mesh.indices);
        return value(renderer->addMesh({.vertices = mesh.vertices,
                                        .indices = mesh.indices,
                                        .meshlets = meshlets.meshlets,
                                        .meshletVertices = meshlets.vertices,
                                        .meshletTriangles = meshlets.triangles}),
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
        unwrap(device->waitIdle(), "waitIdle");
        requireCleanValidation(*device);
    }
    RendererFixture() = default;
    RendererFixture(const RendererFixture&) = delete;
    RendererFixture& operator=(const RendererFixture&) = delete;
    RendererFixture(RendererFixture&&) = delete;
    RendererFixture& operator=(RendererFixture&&) = delete;
};

/// Camera at `position` looking down -Z.
inline renderer::CameraDesc cameraAt(Vec3d position, float verticalFov = 1.0F) {
    return renderer::CameraDesc{.position = position, .verticalFov = verticalFov};
}

inline renderer::Placement placeAt(Vec3d position, Vec3 scale = {1.0F, 1.0F, 1.0F},
                                   Quat rotation = {}) {
    return renderer::Placement{.position = position, .rotation = rotation, .scale = scale};
}

} // namespace kagami::test
