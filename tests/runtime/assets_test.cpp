// SPDX-License-Identifier: Apache-2.0
// Procedural mesh conventions: counter-clockwise front faces agree with the vertex normals.
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/mirror_scene.hpp>

#include <doctest/doctest.h>

#include <cstddef>

namespace kagami::runtime {
namespace {

Vec3 toVec3(const gpu::Float3& f) {
    return {f.x, f.y, f.z};
}

/// Every triangle's winding normal points along its vertices' normals.
bool frontFacesAgree(const MeshBuffers& mesh) {
    for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
        const gpu::MeshVertex& a = mesh.vertices.at(mesh.indices.at(i));
        const gpu::MeshVertex& b = mesh.vertices.at(mesh.indices.at(i + 1));
        const gpu::MeshVertex& c = mesh.vertices.at(mesh.indices.at(i + 2));
        const Vec3 face =
            cross(toVec3(b.position) - toVec3(a.position), toVec3(c.position) - toVec3(a.position));
        if (length(face) < 1e-6F) {
            continue; // Degenerate pole triangles of the UV sphere.
        }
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
    const MeshBuffers panel = makePanel();
    CHECK(frontFacesAgree(panel));
    CHECK(panel.vertices.front().normal.z == doctest::Approx(-1.0F));
}

TEST_CASE("rotationBetween maps one unit vector onto another") {
    const Vec3 forward{0.0F, 0.0F, -1.0F};
    for (const Vec3 to : {Vec3{0.0F, -1.0F, 0.0F}, normalize(Vec3{0.25F, -0.5F, 1.0F}),
                          Vec3{0.0F, 0.0F, 1.0F}, forward}) {
        const Vec3 mapped = rotate(rotationBetween(forward, to), forward);
        CHECK(length(mapped - to) < 1e-5F);
    }
}

} // namespace kagami::runtime
