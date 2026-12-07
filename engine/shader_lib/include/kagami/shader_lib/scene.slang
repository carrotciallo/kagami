// SPDX-License-Identifier: Apache-2.0
// Slang mirror of kagami/shader_lib/scene.hpp (scalar layout, row-major matrices). Field order,
// types and constants must match the C++ header; tests/shader_lib checks the layouts.

static const uint kMeshletMaxVertices = 64;
static const uint kMeshletMaxTriangles = 124;
static const uint kTaskMeshlets = 32;
static const uint kTriangleBits = 7;
static const uint kInvalidInstance = 0xFFFFFFFFu;

static const uint kLightDirectional = 0;
static const uint kLightSpot = 1;
static const uint kLightRect = 2;

static const uint kInstanceLightProxy = 1u << 0;

static const uint kFrameDirectLighting = 1u << 0;
static const uint kFrameIndirectLighting = 1u << 1;

struct MeshVertex
{
    float3 position;
    float3 normal;
    float4 tangent;
    float2 uv;
};

struct Meshlet
{
    float3 center;
    float radius;
    float3 coneApex;
    float coneCutoff;
    float3 coneAxis;
    uint vertexOffset;
    uint triangleOffset;
    uint vertexCount;
    uint triangleCount;
    uint padding;
};

struct MeshRecord
{
    MeshVertex* vertices;
    uint* indices;
    Meshlet* meshlets;
    uint* meshletVertices;
    uint* meshletTriangles;
    uint meshletCount;
    uint triangleCount;
};

struct InstanceRecord
{
    float3x4 objectToWorld;
    float3x4 prevObjectToWorld;
    float3x3 normalToWorld;
    uint mesh;
    uint material;
    uint entity;
    uint flags;
};

struct MaterialRecord
{
    float4 baseColorFactor;
    float3 emissive;
    float metallic;
    float roughness;
    float normalScale;
    uint baseColorTexture;
    uint normalTexture;
    uint metalRoughTexture;
    uint emissiveTexture;
    uint sampler;
    float specular;
};

struct LightRecord
{
    float3 position;
    uint type;
    float3 direction;
    float intensity;
    float3 color;
    float cosOuter;
    float3 tangent;
    float cosInner;
    float3 bitangent;
    float padding;
};

struct TaskItem
{
    uint instance;
    uint meshletBase;
};

struct FrameConstants
{
    float4x4 viewProjection;
    float4x4 prevViewProjection;
    float4x4 inverseViewProjection;
    float4 frustumPlanes[5];
    InstanceRecord* instances;
    MeshRecord* meshes;
    MaterialRecord* materials;
    LightRecord* lights;
    TaskItem* tasks;
    float3 environment;
    float exposure;
    uint2 extent;
    uint lightCount;
    uint tlas;
    uint frameIndex;
    uint flags;
    uint linearSampler;
    uint taskCount;
};

struct PickResult
{
    uint hit;
    uint instance;
    uint entity;
    uint material;
    float3 position;
    float padding;
};
