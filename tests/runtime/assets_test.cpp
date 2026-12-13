// SPDX-License-Identifier: Apache-2.0
// Procedural mesh conventions: counter-clockwise front faces agree with the vertex normals, and no
// triangle has zero area (the renderer derives NaN ray origins from those).
#include <kagami/runtime/assets.hpp>

#include <doctest/doctest.h>

#include <cstddef>

namespace kagami::runtime {
namespace {

Vec3 toVec3(const gpu::Float3& f) {
    return {f.x, f.y, f.z};
}

/// Every triangle has area and its winding normal points along its vertices' normals.
bool frontFacesAgree(const MeshBuffers& mesh) {
    for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
        const gpu::MeshVertex& a = mesh.vertices.at(mesh.indices.at(i));
        const gpu::MeshVertex& b = mesh.vertices.at(mesh.indices.at(i + 1));
        const gpu::MeshVertex& c = mesh.vertices.at(mesh.indices.at(i + 2));
        const Vec3 face =
            cross(toVec3(b.position) - toVec3(a.position), toVec3(c.position) - toVec3(a.position));
        for (const gpu::MeshVertex* v : {&a, &b, &c}) {
            if (dot(face, toVec3(v->normal)) <= 0.0F) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

TEST_CASE("procedural meshes wind counter-clockwise around their normals") {
    MeshBuffers box;
    appendBox(box, {-1.0F, -2.0F, -3.0F}, {1.0F, 2.0F, 3.0F});
    CHECK(box.indices.size() == 36);
    CHECK(frontFacesAgree(box));
    CHECK(frontFacesAgree(makeSphere(1.0F, 8, 16)));
    CHECK(frontFacesAgree(makePlane(2.0F)));
    CHECK(frontFacesAgree(makeRoom({})));
    CHECK(frontFacesAgree(makePrism(1.0F, 2.0F)));
    const MeshBuffers panel = makePanel();
    CHECK(frontFacesAgree(panel));
    CHECK(panel.vertices.front().normal.z == doctest::Approx(-1.0F));
}

} // namespace kagami::runtime
