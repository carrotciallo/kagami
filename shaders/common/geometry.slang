// SPDX-License-Identifier: Apache-2.0
// Surface reconstruction shared by the VisBuffer resolve, the pick pass and indirect-ray hits.
// All positions are camera-relative world space (Charter §6.3): the camera sits at the origin.

import "kagami/shader_lib/scene.slang";

float3 transformPoint(float3x4 m, float3 p)
{
    return mul(m, float4(p, 1.0));
}

// Largest axis scale of m's 3x3: scales object-space radii to world space.
float maxScale(float3x4 m)
{
    return sqrt(max(max(dot(m._m00_m10_m20, m._m00_m10_m20), dot(m._m01_m11_m21, m._m01_m11_m21)),
                    dot(m._m02_m12_m22, m._m02_m12_m22)));
}

// Whether the camera-relative sphere meets the five frustum planes (no far plane: infinite
// Reverse-Z).
bool sphereInFrustum(FrameConstants* frame, float3 center, float radius)
{
    for (uint i = 0; i < 5; ++i)
    {
        float4 plane = frame.frustumPlanes[i];
        if (dot(plane.xyz, center) + plane.w < -radius)
        {
            return false;
        }
    }
    return true;
}

float3 transformDirection(float3x4 m, float3 v)
{
    return mul(m, float4(v, 0.0));
}

// Mesh vertex indices of triangle `triangle` of meshlet `meshlet` (VisBuffer payload).
uint3 meshletTriangleIndices(MeshRecord mesh, uint meshlet, uint triangle)
{
    Meshlet m = mesh.meshlets[meshlet];
    uint packed = mesh.meshletTriangles[m.triangleOffset + triangle];
    uint3 local = uint3(packed & 0xFFu, (packed >> 8) & 0xFFu, (packed >> 16) & 0xFFu);
    return uint3(mesh.meshletVertices[m.vertexOffset + local.x],
                 mesh.meshletVertices[m.vertexOffset + local.y],
                 mesh.meshletVertices[m.vertexOffset + local.z]);
}

// Mesh vertex indices of primitive `primitive` of BLAS LOD `blasLod` (ray-query hits:
// InstanceRecord::blasLod; docs/geometry.md §3.2).
uint3 primitiveIndices(MeshRecord mesh, uint blasLod, uint primitive)
{
    uint* indices = mesh.blasIndices[blasLod];
    return uint3(indices[3 * primitive], indices[3 * primitive + 1], indices[3 * primitive + 2]);
}

// Barycentrics (w0, w1, w2) where the line origin + t * direction meets the triangle's plane.
// Returns `fallback` when the ray is parallel to the plane.
float3 rayBarycentrics(float3 origin, float3 direction, float3 p0, float3 p1, float3 p2,
                       float3 fallback = float3(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0))
{
    float3 e1 = p1 - p0;
    float3 e2 = p2 - p0;
    float3 pv = cross(direction, e2);
    float det = dot(e1, pv);
    if (abs(det) <= 1e-12)
    {
        return fallback;
    }
    float inverseDet = 1.0 / det;
    float3 tv = origin - p0;
    float u = dot(tv, pv) * inverseDet;
    float v = dot(direction, cross(tv, e1)) * inverseDet;
    return float3(1.0 - u - v, u, v);
}

// Whether the vertices of `mesh` move by themselves: the record of a skinned instance.
bool skinned(MeshRecord mesh)
{
    return mesh.prevPositions != nullptr;
}

// Object-space position of vertex `index` in the previous frame.
float3 previousPosition(MeshRecord mesh, uint index)
{
    return skinned(mesh) ? mesh.prevPositions[index] : mesh.vertices[index].position;
}

// Whether the points of `instance` have moved since the previous frame.
bool hasMoved(InstanceRecord instance, MeshRecord mesh)
{
    float3x4 delta = instance.prevObjectToWorld - instance.objectToWorld;
    return skinned(mesh) || any(delta[0] != 0.0) || any(delta[1] != 0.0) || any(delta[2] != 0.0);
}

// Previous minus current world position of the point `w` of triangle `indices`: the motion of its
// instance and, on a skinned mesh, of its vertices.
float3 pointDisplacement(InstanceRecord instance, MeshRecord mesh, uint3 indices, float3 w)
{
    float3 o0 = mesh.vertices[indices.x].position;
    float3 o1 = mesh.vertices[indices.y].position;
    float3 o2 = mesh.vertices[indices.z].position;
    float3x4 delta = instance.prevObjectToWorld - instance.objectToWorld;
    float3 displacement = transformPoint(delta, o0 * w.x + o1 * w.y + o2 * w.z);
    if (skinned(mesh))
    {
        float3 moved = (mesh.prevPositions[indices.x] - o0) * w.x + (mesh.prevPositions[indices.y] - o1) * w.y +
                       (mesh.prevPositions[indices.z] - o2) * w.z;
        displacement += transformDirection(instance.prevObjectToWorld, moved);
    }
    return displacement;
}

struct Surface
{
    float3 position;        // Camera-relative world space.
    float3 geometricNormal; // Unit, facing the incoming ray.
    float3 normal;          // Interpolated vertex normal, unit, same hemisphere as geometricNormal.
    float4 tangent;         // xyz world tangent, w bitangent sign.
    float2 uv;
    float2 uvDdx;           // Texture-coordinate derivatives per pixel (zero for ray hits).
    float2 uvDdy;
    float normalTurn;       // Of the vertex normals per pixel, squared (zero for ray hits).
    uint material;
    uint entity;
    uint flags;
    bool frontFace;         // The ray hit the counter-clockwise (outward) side (docs/rendering.md §8.3).
    float vertexScale;      // Largest |coordinate| of the triangle's camera-relative vertices.
};

// Interpolates triangle `indices` of `instance` at barycentrics `w`. `incoming` is the direction
// of the ray that found the surface (normals are flipped to face it).
Surface interpolateSurface(FrameConstants* frame, uint instanceIndex, uint3 indices, float3 w,
                           float3 incoming)
{
    InstanceRecord instance = frame.instances[instanceIndex];
    MeshRecord mesh = frame.meshes[instance.mesh];
    MeshVertex v0 = mesh.vertices[indices.x];
    MeshVertex v1 = mesh.vertices[indices.y];
    MeshVertex v2 = mesh.vertices[indices.z];
    float3 p0 = transformPoint(instance.objectToWorld, v0.position);
    float3 p1 = transformPoint(instance.objectToWorld, v1.position);
    float3 p2 = transformPoint(instance.objectToWorld, v2.position);

    Surface s;
    s.position = p0 * w.x + p1 * w.y + p2 * w.z;
    float3 extent = max(abs(p0), max(abs(p1), abs(p2)));
    s.vertexScale = max(extent.x, max(extent.y, extent.z));
    float3 geometric = normalize(cross(p1 - p0, p2 - p0));
    float3 normal = v0.normal * w.x + v1.normal * w.y + v2.normal * w.z;
    normal = mul(instance.normalToWorld, normal);
    // Vertex normals that cancel, or are zero, have no direction: one NaN of a pixel spreads over the whole image through
    // the network.
    float square = dot(normal, normal);
    normal = square > 0.0 ? normal / sqrt(square) : geometric;
    s.frontFace = dot(geometric, incoming) <= 0.0;
    if (!s.frontFace)
    {
        geometric = -geometric;
    }
    if (dot(normal, geometric) < 0.0)
    {
        normal = -normal;
    }
    s.geometricNormal = geometric;
    s.normal = normal;
    float4 tangent = v0.tangent * w.x + v1.tangent * w.y + v2.tangent * w.z;
    s.tangent = float4(transformDirection(instance.objectToWorld, tangent.xyz), tangent.w >= 0.0 ? 1.0 : -1.0);
    s.uv = v0.uv * w.x + v1.uv * w.y + v2.uv * w.z;
    s.uvDdx = float2(0.0);
    s.uvDdy = float2(0.0);
    s.normalTurn = 0.0;
    s.material = instance.material;
    s.entity = instance.entity;
    s.flags = instance.flags;
    return s;
}

// The surface that a ray along `incoming` hit: triangle `primitive` of the BLAS that `instance` traces,
// at barycentrics `b` = (w1, w2).
Surface hitSurface(FrameConstants* frame, uint instance, uint primitive, float2 b, float3 incoming)
{
    InstanceRecord record = frame.instances[instance];
    uint3 indices = primitiveIndices(frame.meshes[record.mesh], record.blasLod, primitive);
    return interpolateSurface(frame, instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), incoming);
}

// `direction`, mirrored across the facet with normal `side` when it points behind it. Shading normals
// send some samples below the geometric surface; dropping them would darken curved surfaces.
float3 mirrorAbove(float3 direction, float3 side)
{
    float below = dot(direction, side);
    return below > 0.0 ? direction : normalize(direction - 2.0 * below * side + 1e-4 * side);
}

// --- The view (docs/orthographic.md) ---
//
// Positions are relative to the camera. A perspective view looks from the origin; an orthographic one
// looks along -eye.xyz from the plane through the camera. Passes take rays, view directions and
// distances from these functions, never from a position's length or direction.

bool orthographic(FrameConstants* frame)
{
    return frame.eye.w == 0.0;
}

// Direction of the camera ray through pixel coordinate `pixel` (in pixels, +0.5 for centers).
float3 cameraRay(FrameConstants* frame, float2 pixel)
{
    if (orthographic(frame))
    {
        return -frame.eye.xyz;
    }
    float2 ndc = pixel / float2(frame.extent) * 2.0 - 1.0;
    float4 target = mul(frame.inverseViewProjection, float4(ndc, 1.0, 1.0));
    return normalize(target.xyz / target.w);
}

// Origin of the camera ray through `pixel`.
float3 cameraRayOrigin(FrameConstants* frame, float2 pixel)
{
    if (!orthographic(frame))
    {
        return float3(0.0);
    }
    float2 ndc = pixel / float2(frame.extent) * 2.0 - 1.0;
    float3 near = mul(frame.inverseViewProjection, float4(ndc, 1.0, 1.0)).xyz;
    return near - frame.eye.xyz * dot(near, frame.eye.xyz);
}

// Unit direction from `p` towards the viewer.
float3 directionToViewer(FrameConstants* frame, float3 p)
{
    return orthographic(frame) ? frame.eye.xyz : -normalize(p);
}

// Length of the camera ray that ends at `p`; positive in front of the camera.
float viewDistance(FrameConstants* frame, float3 p)
{
    return orthographic(frame) ? -dot(p, frame.eye.xyz) : length(p);
}

// Distance along the view of a point whose clip position under `viewProjection` is `clip`.
float linearDepth(FrameConstants* frame, float4x4 viewProjection, float4 clip)
{
    return orthographic(frame) ? (1.0 - clip.z) / length(viewProjection[2].xyz) : clip.w;
}

// How the point now at `p`, the surface of `pixel`, has moved since the previous frame, when it was at `before`:
// previous minus current pixel position, and the same of its distance along the view. Out of the image if it was
// behind the camera.
float3 reprojectedMotion(FrameConstants* frame, uint2 pixel, float3 p, float3 before)
{
    float2 center = float2(pixel) + 0.5;
    float4 clip = mul(frame.prevViewProjection, float4(before, 1.0));
    if (clip.w <= 0.0)
    {
        return float3(-center - float2(1.0), 0.0);
    }
    float2 previous = (clip.xy / clip.w * 0.5 + 0.5) * float2(frame.extent);
    float depthChange = linearDepth(frame, frame.prevViewProjection, clip) -
                        linearDepth(frame, frame.viewProjection, mul(frame.viewProjection, float4(p, 1.0)));
    return clamp(float3(previous - (center + frame.jitter), depthChange), float3(-6e4), float3(6e4));
}

// Distance at which a perspective view sees a pixel as large as this one does at `p`: the measure
// for tolerances that follow the pixel size.
float footprintDistance(FrameConstants* frame, float3 p)
{
    return orthographic(frame) ? frame.orthographicDistance : length(p);
}

// World size of a pixel at `p`, per axis x.
float pixelSizeAt(FrameConstants* frame, float2 pixel, float3 p)
{
    if (orthographic(frame))
    {
        return 2.0 / (length(frame.viewProjection[0].xyz) * float(frame.extent.x));
    }
    return length(p) * length(cameraRay(frame, pixel + float2(1.0, 0.0)) - cameraRay(frame, pixel));
}

// Previous clip position of the sky (a point at infinity) seen through raster position `pixel`. In an
// orthographic view every pixel sees the same point: it stays where it is.
float4 previousSkyClip(FrameConstants* frame, float2 pixel)
{
    if (orthographic(frame))
    {
        return float4((pixel + frame.jitter) / float2(frame.extent) * 2.0 - 1.0, 0.0, 1.0);
    }
    return mul(frame.prevViewProjection, float4(cameraRay(frame, pixel), 0.0));
}

// reprojectedMotion() of the sky at `pixel`.
float3 skyMotion(FrameConstants* frame, uint2 pixel)
{
    float2 raster = float2(pixel) + 0.5;
    float4 clip = previousSkyClip(frame, raster);
    return clip.w > 0.0 ? float3((clip.xy / clip.w * 0.5 + 0.5) * float2(frame.extent) - (raster + frame.jitter), 0.0)
                        : float3(-1e4, -1e4, 0.0);
}

// Where internal pixel `pixel` was in the previous frame's unjittered pixel grid (§7.1):
// motion alone, with no jitter delta, so a still camera reads texel-exact without nearest-texel
// Halton drift.
float2 previousUnjitteredPixel(FrameConstants* frame, uint2 pixel, float2 motion)
{
    return (float2(pixel) + 0.5 + motion) / float2(frame.extent) * float2(frame.prevInternalExtent);
}

// A ray and those of the pixels to its right and below.
struct RayBundle
{
    float3 origin[3];
    float3 direction[3];
};

RayBundle cameraRays(FrameConstants* frame, uint2 pixel)
{
    static const float2 kOffsets[] = {float2(0.0), float2(1.0, 0.0), float2(0.0, 1.0)};
    RayBundle rays;
    for (int i = 0; i < 3; ++i)
    {
        float2 raster = float2(pixel) + 0.5 + kOffsets[i];
        rays.origin[i] = cameraRayOrigin(frame, raster);
        rays.direction[i] = cameraRay(frame, raster);
    }
    return rays;
}

// The surface that the first ray meets on triangle `indices`, with the derivatives that the others give it.
Surface surfaceOfRays(FrameConstants* frame, uint instanceIndex, uint3 indices, RayBundle rays)
{
    InstanceRecord instance = frame.instances[instanceIndex];
    MeshRecord mesh = frame.meshes[instance.mesh];
    float3 p0 = transformPoint(instance.objectToWorld, mesh.vertices[indices.x].position);
    float3 p1 = transformPoint(instance.objectToWorld, mesh.vertices[indices.y].position);
    float3 p2 = transformPoint(instance.objectToWorld, mesh.vertices[indices.z].position);
    float3 w = rayBarycentrics(rays.origin[0], rays.direction[0], p0, p1, p2);
    float3 wx = rayBarycentrics(rays.origin[1], rays.direction[1], p0, p1, p2, w);
    float3 wy = rayBarycentrics(rays.origin[2], rays.direction[2], p0, p1, p2, w);
    Surface s = interpolateSurface(frame, instanceIndex, indices, w, rays.direction[0]);
    float2 uv0 = mesh.vertices[indices.x].uv;
    float2 uv1 = mesh.vertices[indices.y].uv;
    float2 uv2 = mesh.vertices[indices.z].uv;
    s.uvDdx = (uv0 * wx.x + uv1 * wx.y + uv2 * wx.z) - s.uv;
    s.uvDdy = (uv0 * wy.x + uv1 * wy.y + uv2 * wy.z) - s.uv;
    float3x3 normals = float3x3(mesh.vertices[indices.x].normal, mesh.vertices[indices.y].normal,
                                mesh.vertices[indices.z].normal);
    float3 n = normalize(mul(w, normals));
    float3 nx = normalize(mul(wx, normals)) - n;
    float3 ny = normalize(mul(wy, normals)) - n;
    s.normalTurn = dot(nx, nx) + dot(ny, ny);
    return s;
}

// VisBuffer surface at pixel `pixel` with texture-coordinate derivatives from ray differentials.
Surface visBufferSurface(FrameConstants* frame, uint2 vis, uint2 pixel)
{
    MeshRecord mesh = frame.meshes[frame.instances[vis.x].mesh];
    uint3 indices = meshletTriangleIndices(mesh, vis.y >> kTriangleBits, vis.y & ((1u << kTriangleBits) - 1u));
    return surfaceOfRays(frame, vis.x, indices, cameraRays(frame, pixel));
}

// The instances[] index of a ray query's hit or candidate, from its custom instance index and its
// geometry index (docs/geometry.md §5.3).
uint tracedInstance(FrameConstants* frame, uint customIndex, uint geometry)
{
    return frame.traceInstances[customIndex + geometry];
}

// Ray origin pushed off a surface along its geometric normal (Wächter & Binder, Ray Tracing
// Gems ch. 6), robust in float32 at any camera-relative distance. A ray hit at `p` passes the
// Surface::vertexScale of its triangle, for a further kSelfHitUlps float32 ulps of that: hardware
// triangle tests round at the scale of the vertices, not of the hit point, so a ray leaving a large
// triangle can hit it again past the first offset. Rays from the gallery's 1 km floor did on NVIDIA
// (#163). A G-buffer position is pulled back far enough already.
float3 offsetRayOrigin(float3 p, float3 n, float vertexScale = 0.0)
{
    const float kSelfHitUlps = 16.0;
    const float origin = 1.0 / 32.0;
    const float floatScale = 1.0 / 65536.0;
    const float intScale = 256.0;
    int3 offset = int3(intScale * n);
    float3 pi = float3(asfloat(asint(p.x) + (p.x < 0.0 ? -offset.x : offset.x)),
                       asfloat(asint(p.y) + (p.y < 0.0 ? -offset.y : offset.y)),
                       asfloat(asint(p.z) + (p.z < 0.0 ? -offset.z : offset.z)));
    float3 moved = float3(abs(p.x) < origin ? p.x + floatScale * n.x : pi.x,
                          abs(p.y) < origin ? p.y + floatScale * n.y : pi.y,
                          abs(p.z) < origin ? p.z + floatScale * n.z : pi.z);
    return moved + n * (vertexScale * kSelfHitUlps / 8388608.0);
}

// The ray from `origin` to where one along `direction` from `p` ends after `distance`: direction in xyz,
// length in w. The offset above grows with the distance from the camera, to 0.5 mm at 30 m. A shadow
// ray that only moves its start by that ends inside the lamp it was sent to, or beside it where the
// lamp's surface turns away, and surfaces close to a lamp stayed dark.
float4 rayToEnd(float3 origin, float3 p, float3 direction, float distance)
{
    if (distance >= 1e15) // Directional light and sky: their squared distance has no float32.
    {
        return float4(direction, distance);
    }
    float3 path = p - origin + direction * distance;
    float pathLength = length(path);
    return float4(path / max(pathLength, 1e-12), pathLength);
}

// The origin of a ray that leaves the ray hit `s` along `n`.
float3 leaveSurface(Surface s, float3 n)
{
    return offsetRayOrigin(s.position, n, s.vertexScale);
}
