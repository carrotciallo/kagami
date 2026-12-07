// SPDX-License-Identifier: Apache-2.0
#pragma once

// GPU scene records shared by the renderer and its Slang passes, mirrored by
// kagami/shader_lib/scene.slang (scalar layout, checked against Slang reflection in
// tests/shader_lib). Positions are camera-relative (Charter §6.3); colors are linear, with the
// color space stated per field (Charter §11.1); photometric quantities are in the units of
// Charter §4.

#include <kagami/shader_lib/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace kagami::gpu {

/// Meshlet limits (meshoptimizer recommendations for mesh shaders).
inline constexpr std::uint32_t kMeshletMaxVertices = 64;
inline constexpr std::uint32_t kMeshletMaxTriangles = 124;
/// Meshlets one task workgroup culls; also the task workgroup size.
inline constexpr std::uint32_t kTaskMeshlets = 32;
/// VisBuffer payload: y = (meshlet << kTriangleBits) | triangle within the meshlet.
inline constexpr std::uint32_t kTriangleBits = 7;
/// VisBuffer x value of pixels no geometry covered.
inline constexpr std::uint32_t kInvalidInstance = 0xFFFFFFFFU;

struct MeshVertex {
    Float3 position;
    Float3 normal;
    Float4 tangent; ///< xyz tangent, w bitangent sign (glTF).
    Float2 uv;
};

/// Object-space bounds and cone (meshopt_computeMeshletBounds).
struct Meshlet {
    Float3 center;
    float radius;
    Float3 coneApex;
    float coneCutoff;
    Float3 coneAxis;
    std::uint32_t vertexOffset;   ///< Into MeshRecord::meshletVertices.
    std::uint32_t triangleOffset; ///< Into MeshRecord::meshletTriangles.
    std::uint32_t vertexCount;
    std::uint32_t triangleCount;
    std::uint32_t padding;
};

struct MeshRecord {
    DeviceAddress vertices;         ///< MeshVertex[]
    DeviceAddress indices;          ///< uint[3 * triangleCount], the BLAS index order.
    DeviceAddress meshlets;         ///< Meshlet[]
    DeviceAddress meshletVertices;  ///< uint[]: mesh vertex index per meshlet vertex.
    DeviceAddress meshletTriangles; ///< uint[]: i0 | i1 << 8 | i2 << 16 per triangle.
    std::uint32_t meshletCount;
    std::uint32_t triangleCount;
};

struct InstanceRecord {
    Float3x4 objectToWorld;     ///< To camera-relative world space.
    Float3x4 prevObjectToWorld; ///< Previous frame, rebased to the current camera origin.
    Float3x3 normalToWorld;     ///< Inverse transpose of objectToWorld's 3x3.
    std::uint32_t mesh;
    std::uint32_t material;
    std::uint32_t entity;
    std::uint32_t flags; ///< kInstance* bits.
};

/// InstanceRecord::flags: the instance is the visible surface of a light that passes sample
/// directly, so indirect rays ignore its emission (no double counting).
inline constexpr std::uint32_t kInstanceLightProxy = 1U << 0U;

/// glTF metallic-roughness. Factors are linear Rec.709 like the glTF source; passes convert to
/// Rec.2020 after multiplying with the sampled texel (Charter §11.1). Texture slots of 0 are
/// absent.
struct MaterialRecord {
    Float4 baseColorFactor;
    Float3 emissive; ///< emissiveFactor * emissiveStrength: nits per unit texel (Charter §4).
    float metallic;
    float roughness;
    float normalScale;
    std::uint32_t baseColorTexture; ///< sRGB-encoded Rec.709.
    std::uint32_t normalTexture;
    std::uint32_t metalRoughTexture; ///< G roughness, B metallic.
    std::uint32_t emissiveTexture;   ///< sRGB-encoded Rec.709.
    std::uint32_t sampler;
    float specular; ///< KHR_materials_specular specularFactor: scales the dielectric F0 (0.04).
};

enum class LightType : std::uint8_t {
    Directional = 0, ///< intensity in lx; direction is the direction light travels.
    Spot = 1,        ///< intensity in cd; cosOuter = -1 makes it a point light.
    Rect = 2,        ///< intensity in nits; one-sided, emitting along direction.
};

struct LightRecord {
    Float3 position; ///< Camera-relative: spot position, rect center.
    std::uint32_t type;
    Float3 direction; ///< Unit vector (see LightType).
    float intensity;
    Float3 color; ///< Linear Rec.2020, luminance (Y) 1.
    float cosOuter;
    Float3 tangent; ///< Rect: half-extent vector along its first side.
    float cosInner;
    Float3 bitangent; ///< Rect: half-extent vector along its second side.
    float padding;
};

/// One task workgroup: up to kTaskMeshlets meshlets of one instance from `meshletBase`.
struct TaskItem {
    std::uint32_t instance;
    std::uint32_t meshletBase;
};

/// FrameConstants::flags
inline constexpr std::uint32_t kFrameDirectLighting = 1U << 0U;
inline constexpr std::uint32_t kFrameIndirectLighting = 1U << 1U;

/// Per-frame constants, read through a device address by every pass.
struct FrameConstants {
    Float4x4 viewProjection;             ///< Camera-relative world -> clip.
    Float4x4 prevViewProjection;         ///< Previous frame, rebased to the current origin.
    Float4x4 inverseViewProjection;      ///< Clip -> camera-relative world.
    std::array<Float4, 5> frustumPlanes; ///< Left, right, bottom, top, near; inside: dot >= 0.
    DeviceAddress instances;             ///< InstanceRecord[]
    DeviceAddress meshes;                ///< MeshRecord[]
    DeviceAddress materials;             ///< MaterialRecord[]
    DeviceAddress lights;                ///< LightRecord[]
    DeviceAddress tasks;                 ///< TaskItem[]
    Float3 environment;                  ///< Uniform environment radiance, linear Rec.2020 nits.
    float exposure;                      ///< 1 / (1.2 * 2^EV100).
    UInt2 extent;
    std::uint32_t lightCount;
    std::uint32_t tlas; ///< gAccelerationStructures slot.
    std::uint32_t frameIndex;
    std::uint32_t flags;
    std::uint32_t linearSampler;
    std::uint32_t taskCount;
};

/// Output of the pick pass. `position` is camera-relative; the CPU adds the origin in double.
struct PickResult {
    std::uint32_t hit;
    std::uint32_t instance;
    std::uint32_t entity;
    std::uint32_t material;
    Float3 position;
    float padding;
};

static_assert(kIsGpuPod<MeshVertex> && sizeof(MeshVertex) == 48 && alignof(MeshVertex) == 4);
static_assert(kIsGpuPod<Meshlet> && sizeof(Meshlet) == 64 && alignof(Meshlet) == 4);
static_assert(offsetof(Meshlet, coneAxis) == 32 && offsetof(Meshlet, triangleCount) == 56);
static_assert(kIsGpuPod<MeshRecord> && sizeof(MeshRecord) == 48 && alignof(MeshRecord) == 8);
static_assert(offsetof(MeshRecord, meshletCount) == 40);
static_assert(kIsGpuPod<InstanceRecord> && sizeof(InstanceRecord) == 148);
static_assert(offsetof(InstanceRecord, normalToWorld) == 96 &&
              offsetof(InstanceRecord, mesh) == 132);
static_assert(kIsGpuPod<MaterialRecord> && sizeof(MaterialRecord) == 64);
static_assert(offsetof(MaterialRecord, emissive) == 16 && offsetof(MaterialRecord, sampler) == 56);
static_assert(kIsGpuPod<LightRecord> && sizeof(LightRecord) == 80);
static_assert(offsetof(LightRecord, color) == 32 && offsetof(LightRecord, bitangent) == 64);
static_assert(kIsGpuPod<TaskItem> && sizeof(TaskItem) == 8);
static_assert(kIsGpuPod<FrameConstants> && sizeof(FrameConstants) == 360 &&
              alignof(FrameConstants) == 8);
static_assert(offsetof(FrameConstants, frustumPlanes) == 192 &&
              offsetof(FrameConstants, instances) == 272 &&
              offsetof(FrameConstants, environment) == 312 &&
              offsetof(FrameConstants, extent) == 328 &&
              offsetof(FrameConstants, taskCount) == 356);
static_assert(kIsGpuPod<PickResult> && sizeof(PickResult) == 32);

} // namespace kagami::gpu
