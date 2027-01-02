// SPDX-License-Identifier: Apache-2.0
// Per-frame scene records: camera matrices, instance/mesh/material/light records, task items
// and TLAS instances, written camera-relative (Charter §6.3) into the frame slot's buffer.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <utility>

namespace kagami::renderer {
gpu::Float3x4 objectToWorld(const Placement& p, const Vec3d& origin) {
    const Vec3 t = toCameraRelative(p.position, origin);
    const Vec3 x = rotate(p.rotation, {p.scale.x, 0, 0});
    const Vec3 y = rotate(p.rotation, {0, p.scale.y, 0});
    const Vec3 z = rotate(p.rotation, {0, 0, p.scale.z});
    return {{{{x.x, y.x, z.x, t.x}, {x.y, y.y, z.y, t.y}, {x.z, y.z, z.z, t.z}}}};
}

namespace {

constexpr std::uint64_t kSectionAlignment = 64;
constexpr std::uint32_t kMinTlasInstances = 64;

/// Meshlets that a VisBuffer bucket can draw in one phase: half of the mesh workgroups that Vulkan
/// guarantees per draw. Lists for all that the task items could hold took 1 GiB in Stress-7b,
/// where a frame draws less than one in a thousand.
constexpr std::uint32_t kMostListed = 1U << 21U;

// Task items covering `meshlets` meshlets, kTaskMeshlets each.
[[nodiscard]] constexpr std::uint32_t taskItems(std::uint32_t meshlets) {
    return (meshlets + gpu::kTaskMeshlets - 1) / gpu::kTaskMeshlets;
}
/// Rec.2020 luminance weights (Y row of the RGB -> XYZ matrix).
constexpr std::array kRec2020Luminance{0.2627002120F, 0.6779980715F, 0.0593017165F};

[[nodiscard]] gpu::Float3 toGpu(const Vec3& v) {
    return {v.x, v.y, v.z};
}

/// Inverse transpose of rotation * scale: rotation * scale^-1.
[[nodiscard]] gpu::Float3x3 normalToWorld(const Placement& p) {
    const Vec3 x = rotate(p.rotation, {1.0F / p.scale.x, 0, 0});
    const Vec3 y = rotate(p.rotation, {0, 1.0F / p.scale.y, 0});
    const Vec3 z = rotate(p.rotation, {0, 0, 1.0F / p.scale.z});
    return {{{{x.x, y.x, z.x}, {x.y, y.y, z.y}, {x.z, y.z, z.z}}}};
}

[[nodiscard]] gpu::LightRecord lightRecord(const LightDesc& light, const Vec3d& origin) {
    const float luminance = (light.color[0] * kRec2020Luminance[0]) +
                            (light.color[1] * kRec2020Luminance[1]) +
                            (light.color[2] * kRec2020Luminance[2]);
    const float norm = luminance > 0.0F ? 1.0F / luminance : 0.0F;
    const Quat& q = light.placement.rotation;
    gpu::LightRecord r{};
    r.position = toGpu(toCameraRelative(light.placement.position, origin));
    r.direction = toGpu(rotate(q, {0, 0, -1}));
    r.intensity = light.intensity;
    r.color = {light.color[0] * norm, light.color[1] * norm, light.color[2] * norm};
    switch (light.type) {
    case LightType::Directional:
        r.type = static_cast<std::uint32_t>(gpu::LightType::Directional);
        r.radius = std::max(light.angularRadius, 0.0F);
        break;
    case LightType::Spot:
        r.type = static_cast<std::uint32_t>(gpu::LightType::Spot);
        r.cosOuter = light.outerConeAngle >= kPi ? -1.0F : std::cos(light.outerConeAngle);
        r.cosInner = light.outerConeAngle >= kPi ? -1.0F : std::cos(light.innerConeAngle);
        r.radius = std::max(light.radius, 0.0F);
        r.tangent = toGpu(rotate(q, {1, 0, 0}));
        r.bitangent = toGpu(rotate(q, {0, 1, 0}));
        r.solidAngle = 2.0F * kPi * (1.0F - r.cosOuter);
        if (light.profile.isValid()) {
            r.solidAngle = std::min(r.solidAngle, light.profileSolidAngle);
        }
        break;
    case LightType::Rect:
        r.type = static_cast<std::uint32_t>(gpu::LightType::Rect);
        r.tangent = toGpu(rotate(q, {light.size[0] * 0.5F, 0, 0}));
        r.bitangent = toGpu(rotate(q, {0, light.size[1] * 0.5F, 0}));
        break;
    }
    return r;
}

/// Sets the image slots of `record`; false when `light` does not allow its images.
[[nodiscard]] bool attachImages(const LightDesc& light,
                                const HandlePool<ImageResource, ImageTag>& images,
                                gpu::LightRecord& record) {
    const auto slot = [&images](ImageId id, std::uint32_t& out) {
        const ImageResource* image = id.isValid() ? images.get(id) : nullptr;
        out = image != nullptr ? image->sampled : 0U;
        return !id.isValid() || image != nullptr;
    };
    const bool spot = light.type == LightType::Spot;
    const bool attached = light.profile.isValid() || light.gobo.isValid();
    return (!attached || spot) && (!light.profile.isValid() || light.profileSolidAngle > 0.0F) &&
           (!light.gobo.isValid() || light.outerConeAngle < 0.5F * kPi) &&
           slot(light.profile, record.profile) && slot(light.gobo, record.gobo);
}

/// Fills `lights`, directional lights first (light selection picks them by index,
/// docs/rendering.md §4.1), and returns the sun's record before any atmospheric attenuation.
/// A positive `viewRadius` (km) attenuates the sun by the atmosphere seen from there. `keys` and
/// `previousKeys` are the lightKey()s of `frame.lights` and of `previous`, last frame's.
[[nodiscard]] Result<std::optional<gpu::LightRecord>>
buildLights(const FrameDesc& frame, const Vec3d& origin, double viewRadius,
            const HandlePool<ImageResource, ImageTag>& images, std::span<const std::uint64_t> keys,
            std::span<const std::uint64_t> previousKeys, std::span<const LightDesc> previous,
            std::vector<gpu::LightRecord>& lights, std::vector<std::uint32_t>& rayLights) {
    lights.clear();
    lights.reserve(frame.lights.size());
    std::optional<gpu::LightRecord> sun;
    for (const LightDesc& light : frame.lights) {
        gpu::LightRecord record = lightRecord(light, origin);
        if (!attachImages(light, images, record)) {
            return makeError(ErrorCode::InvalidArgument,
                             "IES profiles and gobos need a spot light, a known image, a positive "
                             "profile solid angle and, for gobos, an outer cone below 90 degrees");
        }
        if (light.sun) {
            if (sun || light.type != LightType::Directional) {
                return makeError(ErrorCode::InvalidArgument,
                                 "a frame has at most one sun, and it is a directional light");
            }
            sun = record;
            if (viewRadius > 0.0) {
                Renderer::Impl::attenuateSun(record, viewRadius);
            }
        }
        const std::size_t i = lights.size();
        record.changed = i >= previousKeys.size() || keys[i] != previousKeys[i] ? 1U : 0U;
        if (light.type == LightType::Directional) {
            const LightDesc& before = i < previous.size() ? previous[i] : light;
            record.tangent = toGpu(rotate(before.placement.rotation, {0, 0, -1}));
        }
        lights.push_back(record);
    }
    std::ranges::stable_partition(lights, [](const gpu::LightRecord& l) {
        return l.type == static_cast<std::uint32_t>(gpu::LightType::Directional);
    });
    // BSDF rays cannot hit delta lights. Keep original, post-sort IDs and iteration order.
    rayLights.clear();
    for (std::uint32_t i = 0; i < lights.size(); ++i) {
        if (lights[i].radius > 0.0F ||
            lights[i].type == static_cast<std::uint32_t>(gpu::LightType::Rect)) {
            rayLights.push_back(i);
        }
    }
    return sun;
}

/// The TLAS mask bit of what the camera sees.
std::uint32_t cameraMask(const InstanceDesc& desc) {
    return desc.cameraHidden ? 0U : gpu::kTlasMaskCamera;
}

InstanceRouting routeInstance(std::uint32_t materialFlags, bool moving) {
    const std::uint32_t alphaMode = materialFlags & gpu::kMaterialAlphaModeMask;
    const bool masked = alphaMode == gpu::kAlphaModeMask;
    const bool doubleSided = (materialFlags & gpu::kMaterialDoubleSided) != 0U;
    InstanceRouting routing{.bucket = visBucket(masked, doubleSided), .doubleSided = doubleSided};
    if (alphaMode == gpu::kAlphaModeBlend) {
        routing.translucent = true;
        routing.tlasMask = gpu::kTlasMaskAlphaBlend;
    } else if ((materialFlags & gpu::kMaterialTransmission) != 0U) {
        routing.translucent = true;
        routing.tlasMask = gpu::kTlasMaskTransmissive;
    } else if ((materialFlags & gpu::kMaterialSubsurface) != 0U) {
        routing.tlasMask |= gpu::kTlasMaskSubsurface;
    } else if ((materialFlags & gpu::kMaterialThroughHair) != 0U) {
        routing.tlasMask |= gpu::kTlasMaskThroughHair;
    }
    const bool still = !moving && (routing.tlasMask & gpu::kTlasMaskOpaque) != 0U;
    routing.tlasMask |= still ? gpu::kTlasMaskStill : 0U;
    if (masked) {
        routing.tlasFlags = rhi::kInstanceForceNoOpaque;
    }
    return routing;
}

template <typename T>
void writeSection(std::span<std::byte> bytes, std::uint64_t offset, std::span<const T> data) {
    if (data.empty()) {
        return; // An empty span may carry a null pointer, which memcpy must not receive.
    }
    std::memcpy(bytes.subspan(offset).data(), data.data(), data.size_bytes());
}

void writeCacheCell(const Vec3d& origin, gpu::FrameConstants& constants) {
    // docs/rendering.md §5.1: world-stable cache cells from the double camera position, addressed
    // modulo 2^32 (#96 A29). The reduction is exact in double, so the conversion is defined at
    // every finite position; the shader adds and shifts in the same modular arithmetic.
    constexpr double kCacheCell = 0.025;
    constexpr double kCellWrap = 4294967296.0; // 2^32
    const std::array<double, 3> camera{origin.x, origin.y, origin.z};
    std::array<std::int32_t, 3> cell{};
    std::array<float, 3> remainder{};
    for (std::size_t i = 0; i < camera.size(); ++i) {
        const double c = std::floor(camera[i] / kCacheCell);
        const double wrapped = c - (kCellWrap * std::floor(c / kCellWrap)); // [0, 2^32)
        cell[i] = static_cast<std::int32_t>(static_cast<std::uint32_t>(wrapped));
        remainder[i] = static_cast<float>(camera[i] - (c * kCacheCell));
    }
    constants.cacheCellX = cell[0];
    constants.cacheCellY = cell[1];
    constants.cacheCellZ = cell[2];
    constants.cacheRemainder = {remainder[0], remainder[1], remainder[2]};
}

[[nodiscard]] bool sameTransform(const gpu::Float3x4& a, const gpu::Float3x4& b) {
    return std::ranges::equal(a.rows, b.rows, [](const gpu::Float4& x, const gpu::Float4& y) {
        return x.x == y.x && x.y == y.y && x.z == y.z && x.w == y.w;
    });
}

/// Adds `tasks` task items to the last chunk of a bucket, or to a new one when they would overflow
/// one draw (addMesh caps a single mesh), and returns the chunk.
[[nodiscard]] std::uint32_t addToChunk(std::vector<std::uint32_t>& chunks, std::uint32_t tasks) {
    if (chunks.empty() || chunks.back() + tasks > rhi::kMaxMeshTaskGroupsX) {
        chunks.push_back(0);
    }
    chunks.back() += tasks;
    return static_cast<std::uint32_t>(chunks.size() - 1);
}

[[nodiscard]] bool emissive(const gpu::MaterialRecord& m) {
    return m.emissive.x > 0.0F || m.emissive.y > 0.0F || m.emissive.z > 0.0F;
}

[[nodiscard]] Result<void> checkInstance(const MeshResource* mesh,
                                         const Renderer::Impl::MaterialGpu* material) {
    if (mesh == nullptr || material == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "instance names an unknown mesh or material");
    }
    if (!mesh->paging && emissive(material->record) && !mesh->emitterWeights &&
        mesh->positions.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "enable emitter geometry for mesh: " + mesh->name);
    }
    if (mesh->paging && emissive(material->record)) {
        return makeError(ErrorCode::InvalidArgument,
                         "an emissive instance needs a mesh without a streamed page: " +
                             mesh->name);
    }
    return {};
}

/// docs/geometry.md §5.1: instances whose rays stay on BLAS LOD0. Emitters (EmissiveInstance
/// indexes LOD0), and materials whose own rays must find their own back faces.
[[nodiscard]] bool rtPinned(const InstanceDesc& desc, const gpu::MaterialRecord& m,
                            const InstanceRouting& routing) {
    return desc.lightProxy || emissive(m) || routing.tlasMask == gpu::kTlasMaskTransmissive ||
           (m.flags & gpu::kMaterialSubsurface) != 0U;
}

[[nodiscard]] std::uint32_t instanceFlags(const InstanceDesc& desc, bool moving) {
    return (desc.lightProxy ? gpu::kInstanceLightProxy : 0U) | (moving ? gpu::kInstanceMoving : 0U);
}

/// From the camera to the object-space point `c`.
[[nodiscard]] float squaredDistance(const Placement& at, const Vec3& c, const Vec3d& origin) {
    const Vec3 offset = rotate(at.rotation, {c.x * at.scale.x, c.y * at.scale.y, c.z * at.scale.z});
    const Vec3 p = offset + toCameraRelative(at.position, origin);
    return dot(p, p);
}

/// The left, right, bottom, top and near planes of `vp` with normals of length 1.
[[nodiscard]] std::array<gpu::Float4, 5> frustumPlanes(const Mat4& vp) {
    // Gribb-Hartmann planes for Vulkan clip space: -w <= x, y <= w and z <= w (reverse-Z near).
    const auto& m = vp.rows;
    const auto plane = [&](const Vec4& row, float sign) -> gpu::Float4 {
        const Vec3 n{m[3].x + (sign * row.x), m[3].y + (sign * row.y), m[3].z + (sign * row.z)};
        const float inv = 1.0F / length(n);
        return {n.x * inv, n.y * inv, n.z * inv, (m[3].w + (sign * row.w)) * inv};
    };
    return {plane(m[0], 1.0F), plane(m[0], -1.0F), plane(m[1], 1.0F), plane(m[1], -1.0F),
            plane(m[2], -1.0F)};
}

/// What tells the instances of a frame apart in the next one: the entity, and which of its
/// instances in a row.
class InstanceKeys {
public:
    [[nodiscard]] std::uint64_t next(std::uint32_t entity) {
        occurrence_ = entity == entity_ ? occurrence_ + 1 : 0;
        entity_ = entity;
        return (std::uint64_t{entity} << 32U) | occurrence_;
    }

private:
    std::optional<std::uint32_t> entity_;
    std::uint32_t occurrence_ = 0;
};

} // namespace

Result<void> Renderer::Impl::reserveTlas(FrameSlot& slot, std::uint32_t count) const {
    if (slot.tlasCapacity >= std::max(count, 1U)) {
        return {};
    }
    const std::uint32_t capacity = std::max({count, slot.tlasCapacity * 2, kMinTlasInstances});
    device->destroyAccelerationStructure(slot.tlas);
    device->destroyAccelerationStructure(slot.tlasTransmissive);
    device->destroyBuffer(slot.instanceStaging);
    device->destroyBuffer(slot.instanceBuffer);
    slot.tlas = {};
    slot.tlasTransmissive = {};
    slot.instanceStaging = {};
    slot.instanceBuffer = {};
    slot.tlasCapacity = 0;
    const std::uint64_t bytes =
        std::uint64_t{capacity} * sizeof(rhi::AccelerationStructureInstance);
    auto staging = device->createBuffer(rhi::BufferDesc{.size = bytes,
                                                        .usage = rhi::BufferUsage::TransferSrc,
                                                        .location = rhi::MemoryLocation::Upload,
                                                        .category = rhi::MemoryCategory::Staging,
                                                        .debugName = "tlas_instances_staging"});
    if (!staging) {
        return std::unexpected(staging.error());
    }
    slot.instanceStaging = *staging;
    auto buffer = device->createBuffer(rhi::BufferDesc{
        .size = bytes,
        .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::AccelerationStructureInput,
        .category = rhi::MemoryCategory::AccelerationStructures,
        .debugName = "tlas_instances"});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    slot.instanceBuffer = *buffer;
    auto tlas = device->createTlas(rhi::TlasDesc{.maxInstances = capacity, .debugName = "tlas"});
    if (!tlas) {
        return std::unexpected(tlas.error());
    }
    slot.tlas = *tlas;
    // Sized like tlas: it holds a subset of the same instances.
    auto transmissive = device->createTlas(
        rhi::TlasDesc{.maxInstances = capacity, .debugName = "tlas_transmissive"});
    if (!transmissive) {
        return std::unexpected(transmissive.error());
    }
    slot.tlasTransmissive = *transmissive;
    slot.tlasCapacity = capacity;
    return {};
}

void Renderer::Impl::clearInstances() {
    scratchInstances.clear();
    scratchCullItems.clear();
    for (auto& bucket : scratchBucketItems) {
        bucket.clear();
    }
    for (auto& chunks : scratchBucketChunks) {
        chunks.clear();
    }
    scratchTlasInstances.clear();
    scratchTraceInstances.clear();
    scratchTransmissiveTlasInstances.clear();
    translucentDraws.clear();
    beginPoses();
}

namespace {

void emitInstanceDraw(Renderer::Impl& impl, std::uint32_t index, const InstanceDesc& desc,
                      const MeshResource& mesh, const Vec3& boundsCenter,
                      const InstanceRouting& routing, bool forward, const Vec3d& origin) {
    if (desc.cameraHidden) {
        return; // In the TLAS only.
    }
    if (forward && routing.translucent) {
        impl.translucentDraws.push_back(
            {.instance = index,
             .meshletCount = mesh.meshletCount,
             .doubleSided = routing.doubleSided,
             .blend = routing.tlasMask == gpu::kTlasMaskAlphaBlend,
             .distance2 = squaredDistance(desc.current, boundsCenter, origin)});
        return;
    }
    const std::uint32_t tasks = taskItems(mesh.meshletCount);
    impl.scratchBucketItems[routing.bucket].push_back(gpu::CullItem{
        .instance = index,
        .slot = addToChunk(impl.scratchBucketChunks[routing.bucket], tasks),
        .visibility = 1 + tasks}); // prepareCulling replaces the word count with its base.
}

} // namespace

void Renderer::Impl::resetSolidLightingState() noexcept {
    scratchParticles.clear();
    particleOrder = 0;
    scratchFogVolumes.clear();
    scratchToonMaterials.clear();
    scratchLights.clear();
    scratchRayLights.clear();
    scratchMirrors.clear();
    scratchMirrorLights.clear();
    atmosphere.active = false;
    fog.active = false;
    fog.shaftSuns = 0;
    fog.shaftMirrors = 0;
}

Result<void> Renderer::Impl::gatherLitSceneData(const FrameDesc& frame, const Vec3d& origin,
                                                gpu::FrameConstants& constants,
                                                gpu::SkyRecord& skyRecord, std::uint32_t& toonKey,
                                                bool& atmosphereMode) {
    if (auto gathered = gatherParticles(frame, origin); !gathered) {
        return gathered;
    }
    if (auto gathered = gatherFogVolumes(frame, origin); !gathered) {
        return gathered;
    }
    const auto gatheredToon = gatherToon(frame);
    if (!gatheredToon) {
        return std::unexpected(gatheredToon.error());
    }
    toonKey = *gatheredToon;
    atmosphereMode = frame.environment.mode == EnvironmentMode::Atmosphere;
    const double viewRadius = atmosphereViewRadius(frame.camera);
    frameLights.assign(frame.lights.begin(), frame.lights.end());
    frameLightKeys.clear();
    std::ranges::transform(frame.lights, std::back_inserter(frameLightKeys), lightKey);
    const auto built =
        buildLights(frame, origin, atmosphereMode ? viewRadius : 0.0, images, frameLightKeys,
                    historyLightKeys, historyLights, scratchLights, scratchRayLights);
    if (!built) {
        return std::unexpected(built.error());
    }
    const std::optional<gpu::LightRecord>& sun = *built;
    if (auto gathered = gatherMirrors(frame, origin, scratchLights, constants); !gathered) {
        return gathered;
    }
    if (auto mapped = writeEnvironment(frame.environment, constants); !mapped) {
        return mapped;
    }
    const bool sky =
        constants.environmentMap != 0 || (atmosphereMode && sun && sun->intensity > 0.0F);
    buildEmitters(scratchInstances, frame.instances, scratchLights, sky, constants);
    const auto skyData = prepareSky(atmosphereMode, sun, viewRadius);
    if (!skyData) {
        return std::unexpected(skyData.error());
    }
    skyRecord = *skyData;
    return {};
}

Result<void> Renderer::Impl::finalizeLitConstants(const FrameDesc& frame, FrameSlot& slot,
                                                  bool atmosphereMode,
                                                  gpu::FrameConstants& constants) {
    constants.radianceCache = device->bufferAddress(radianceCache);
    constants.lightMix =
        constants.radianceCache + (std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheSlot));
    constants.fogRequests =
        constants.lightMix + (std::uint64_t{gpu::kLightMixCells} * sizeof(std::uint32_t));
    constants.rayLightBins =
        constants.fogRequests + (std::uint64_t{gpu::kFogRequests} * sizeof(gpu::FogRequest));
    if (auto r = writeEmitters(slot, constants); !r) {
        return r;
    }
    constants.exposure = 1.0F / (1.2F * std::exp2(autoExposure.frameEv100));
    // Pre-exposed histories hold the previous frame's exposure (Manual EV100 edits, Auto).
    const float previous = std::exchange(autoExposure.previousExposure, constants.exposure);
    constants.exposureRatio = previous > 0.0F ? constants.exposure / previous : 1.0F;
    // Pass TLAS device addresses: Intel Windows driver 32.0.101.9261 misses non-zero AS
    // descriptor array slots (#231).
    constants.tlas = device->accelerationStructureAddress(slot.tlas);
    constants.tlasTransmissive = device->accelerationStructureAddress(slot.tlasTransmissive);
    trackLighting(frame.environment);
    ultraTransmission = frame.ultraTransmission;
    constants.flags = (frame.directLighting ? gpu::kFrameDirectLighting : 0U) |
                      (frame.indirectLighting ? gpu::kFrameIndirectLighting : 0U) |
                      (atmosphereMode ? gpu::kFrameAtmosphere : 0U) |
                      (transmissiveInstances != 0 ? gpu::kFrameTransmissive : 0U) |
                      (ultraTransmission ? gpu::kFrameUltraTransmission : 0U) |
                      (dynamicLighting ? gpu::kFrameDynamicLighting : 0U) |
                      (subsurfacePass ? gpu::kFrameSubsurface : 0U) |
                      (emitterTable.powerChanged ? gpu::kFrameLampsChanged : 0U);
    return prepareFog(frame, constants);
}

void Renderer::Impl::traceInstance(std::uint32_t index, const InstanceDesc& desc,
                                   const InstanceRouting& routing,
                                   rhi::AccelerationStructureHandle blas) {
    // Transmissive instances go last, so that tlasTransmissive builds from that range.
    (routing.tlasMask == gpu::kTlasMaskTransmissive ? scratchTransmissiveTlasInstances
                                                    : scratchTlasInstances)
        .push_back(rhi::makeInstance(scratchInstances[index].objectToWorld,
                                     device->accelerationStructureAddress(blas),
                                     static_cast<std::uint32_t>(scratchTraceInstances.size()),
                                     routing.tlasMask | cameraMask(desc), routing.tlasFlags));
    scratchTraceInstances.push_back(index);
}

void Renderer::Impl::traceBatches(const FrameDesc& frame, RtView& rt, const Vec3d& origin) {
    updateBatches();
    rtTiers.resize(std::max(rtTiers.size(), scratchInstances.size()));
    for (const std::uint32_t index : staticBatches.alone) {
        const InstanceDesc& desc = frame.instances[index];
        MeshResource& mesh = *meshes.get(desc.mesh);
        if (const auto lod = traceLod(index, desc, mesh, false, false, rt, origin)) {
            scratchInstances[index].blasLod = *lod;
            traceInstance(index, desc,
                          routeInstance(materials.get(desc.material)->record.flags, false),
                          mesh.blas.at(*lod).handle);
        }
    }
    for (const StaticBatch& batch : staticBatches.batches) {
        if (batch.level.state == BlasState::Absent) {
            continue;
        }
        const bool opaque = std::ranges::all_of(batch.members, &StaticBatch::Member::opaque);
        scratchTlasInstances.push_back(rhi::makeInstance(
            objectToWorld(Placement{.position = batch.origin, .rotation = batch.turn}, origin),
            device->accelerationStructureAddress(batch.level.handle),
            static_cast<std::uint32_t>(scratchTraceInstances.size()),
            gpu::kTlasMaskOpaque | gpu::kTlasMaskStill | gpu::kTlasMaskCamera,
            opaque ? rhi::kInstanceForceOpaque : 0U));
        scratchTraceInstances.insert(scratchTraceInstances.end(), batch.found.begin(),
                                     batch.found.end());
    }
}

Result<void> Renderer::Impl::gatherInstances(const FrameDesc& frame, const Vec3d& origin,
                                             std::uint32_t slotIndex) {
    auto& instances = scratchInstances;
    auto& tlasInstances = scratchTlasInstances;
    auto& transmissiveTlas = scratchTransmissiveTlasInstances;
    clearInstances();
    dynamicLighting = false;
    std::uint32_t materialFlags = 0;
    instances.reserve(frame.instances.size());
    tlasInstances.reserve(frame.instances.size());
    lastTriangles = 0;
    const bool solid = isSolidView(frame.view);
    // The reference traces translucents itself; keeping them in its VisBuffer keeps readbacks
    // (visibility, depth) the same for every material.
    const bool forward = frame.accumulation != Accumulation::Converge && !solid;
    RtView rt = solid ? RtView{} : rtView(frame);
    InstanceKeys keys;
    beginBatches();
    for (std::size_t i = 0; i < frame.instances.size(); ++i) {
        const InstanceDesc& desc = frame.instances[i];
        MeshResource* mesh = meshes.get(desc.mesh);
        const MaterialGpu* material = materials.get(desc.material);
        if (auto usable = checkInstance(mesh, material); !usable) {
            return usable;
        }
        materialFlags |= material->record.flags;
        const auto index = static_cast<std::uint32_t>(instances.size());
        const gpu::Float3x4 transform = objectToWorld(desc.current, origin);
        const gpu::Float3x4 previous = objectToWorld(desc.previous, origin);
        const auto geometry = poseInstance(frame, desc, *mesh, slotIndex, solid);
        if (!geometry) {
            return std::unexpected(geometry.error());
        }
        const bool moving = geometry->moving || !sameTransform(transform, previous);
        dynamicLighting |= moving;
        const InstanceRouting routing = routeInstance(material->record.flags, moving);
        const bool pinned = mesh->skin || rtPinned(desc, material->record, routing);
        const std::uint64_t batchKey = keys.next(desc.entity);
        const bool batched =
            !solid && desc.stationary && !pinned && !desc.cameraHidden &&
            !restless(batchKey, moving) &&
            routing.tlasMask == (gpu::kTlasMaskOpaque | gpu::kTlasMaskStill) &&
            joinBatch(batchKey, desc, *mesh, routing.tlasFlags == rhi::kInstanceForceOpaque, index);
        // Skinned meshes have LOD0 only and stay in the TLAS.
        const std::optional<std::uint32_t> blasLod =
            solid || batched ? std::nullopt
                             : traceLod(instances.size(), desc, *mesh, pinned,
                                        forward && routing.translucent, rt, origin);
        instances.push_back(gpu::InstanceRecord{.objectToWorld = transform,
                                                .prevObjectToWorld = previous,
                                                .normalToWorld = normalToWorld(desc.current),
                                                .mesh = geometry->mesh,
                                                .material = desc.material.index(),
                                                .entity = desc.entity,
                                                .flags = instanceFlags(desc, moving),
                                                .blasLod = blasLod.value_or(0)});
        emitInstanceDraw(*this, index, desc, *mesh, geometry->boundsCenter, routing, forward,
                         origin);
        if (blasLod) {
            traceInstance(index, desc, routing,
                          mesh->skin ? geometry->posedBlas : mesh->blas.at(*blasLod).handle);
        }
        lastTriangles += mesh->triangleCount;
    }
    if (!solid) {
        traceBatches(frame, rt, origin);
    }
    transmissiveInstances = static_cast<std::uint32_t>(transmissiveTlas.size());
    tlasInstances.insert(tlasInstances.end(), transmissiveTlas.begin(), transmissiveTlas.end());
    // Secondary rays can hit off-screen instances. Select once over the whole TLAS, not draws.
    lighting =
        (materialFlags & gpu::kMaterialExtension) != 0U ? pipelines.extended : pipelines.base;
    subsurfacePass = frame.subsurface && (materialFlags & gpu::kMaterialSubsurface) != 0U;
    if (transmissiveInstances != 0) {
        lighting.cacheUpdate = pipelines.cacheUpdateGlass;
    }
    layoutCullItems();
    return prepareCulling(frame);
}

void Renderer::Impl::layoutCullItems() {
    auto& items = scratchCullItems;
    // docs/geometry.md §4.1: instance_cull appends each chunk's visible instances from its base.
    std::uint32_t taskEnd = 0;
    visMeshlets = 0;
    visDraws.clear();
    for (std::size_t b = 0; b < kVisBuckets; ++b) {
        const auto firstSlot = static_cast<std::uint32_t>(visDraws.size());
        const std::uint32_t bucketTasks = taskEnd;
        for (const std::uint32_t tasks : scratchBucketChunks[b]) {
            visDraws.push_back(VisDraw{.bucket = b, .taskBase = taskEnd, .list = {}});
            taskEnd += tasks;
        }
        const MeshletList list{
            .slot = firstSlot,
            .first = visMeshlets,
            .capacity = std::min((taskEnd - bucketTasks) * gpu::kTaskMeshlets, kMostListed)};
        for (VisDraw& draw : std::span(visDraws).subspan(firstSlot)) {
            draw.list = list;
        }
        visMeshlets += list.capacity;
        for (gpu::CullItem item : scratchBucketItems[b]) {
            item.slot += firstSlot;
            item.taskBase = visDraws[item.slot].taskBase;
            items.push_back(item);
        }
    }
    visCullItems = static_cast<std::uint32_t>(items.size());
    // §9.1: back to front by bounds center; ties keep submission order. Each draw has its own
    // slot, so culling keeps the order.
    std::ranges::stable_sort(translucentDraws, std::ranges::greater{}, &TranslucentDraw::distance2);
    std::uint32_t listEnd = 2 * visMeshlets; // Of both phases.
    for (std::size_t i = 0; i < translucentDraws.size(); ++i) {
        TranslucentDraw& draw = translucentDraws[i];
        draw.taskBase = taskEnd;
        draw.list = {.slot = static_cast<std::uint32_t>(visDraws.size() + i),
                     .first = listEnd,
                     .capacity = taskItems(draw.meshletCount) * gpu::kTaskMeshlets};
        listEnd += draw.list.capacity;
        items.push_back(gpu::CullItem{.instance = draw.instance,
                                      .slot = draw.list.slot,
                                      .taskBase = draw.taskBase,
                                      .visibility = gpu::kNoVisibility});
        taskEnd += taskItems(draw.meshletCount);
    }
    cullItemCount = static_cast<std::uint32_t>(items.size());
    drawSlotCount = static_cast<std::uint32_t>(visDraws.size() + translucentDraws.size());
    taskCapacity = taskEnd;
    // The graph makes new allocations when the size changes.
    meshletEntries = std::max(meshletEntries, std::bit_ceil(listEnd));
}

std::array<gpu::Float4, 3> boxRows(const Placement& box, const Vec3& center) {
    const std::array<Vec3, 3> axes{rotate(box.rotation, {2.0F / box.scale.x, 0, 0}),
                                   rotate(box.rotation, {0, 2.0F / box.scale.y, 0}),
                                   rotate(box.rotation, {0, 0, 2.0F / box.scale.z})};
    std::array<gpu::Float4, 3> rows{};
    for (std::size_t i = 0; i < axes.size(); ++i) {
        const Vec3& a = axes.at(i);
        rows.at(i) = {a.x, a.y, a.z, -dot(a, center)};
    }
    return rows;
}

Result<void> Renderer::Impl::gatherDecals(const FrameDesc& frame, const Vec3d& origin) {
    scratchDecals.clear();
    if (frame.decals.size() > gpu::kMaxDecals) {
        return makeError(ErrorCode::InvalidArgument, "more than kMaxDecals decals");
    }
    for (const DecalDesc& decal : frame.decals) {
        const Vec3& scale = decal.placement.scale;
        // Written so NaN fails every test.
        const bool fade = decal.angleFade >= 0.0F && decal.angleFade <= 0.5F * kPi;
        if (materials.get(decal.material) == nullptr || !(scale.x > 0.0F) || !(scale.y > 0.0F) ||
            !(scale.z > 0.0F) || !fade) {
            return makeError(ErrorCode::InvalidArgument,
                             "decals need a known material, a positive box and an angle fade in "
                             "[0, pi / 2]");
        }
        scratchDecals.push_back(
            {.rows = boxRows(decal.placement, toCameraRelative(decal.placement.position, origin)),
             .material = decal.material.index(),
             .cosFade = std::cos(decal.angleFade)});
    }
    return {};
}

void Renderer::Impl::gatherMeshes() {
    // Removed meshes leave index holes, which no instance names.
    std::uint32_t meshSlots = 0;
    for (const MeshId id : meshOrder) {
        meshSlots = std::max(meshSlots, id.index() + 1);
    }
    scratchMeshes.assign(meshSlots, gpu::MeshRecord{});
    for (const MeshId id : meshOrder) {
        scratchMeshes[id.index()] = meshes.get(id)->record;
    }
}

Result<void> Renderer::Impl::writeScene(const FrameDesc& frame, platform::Extent extent,
                                        std::uint32_t slotIndex) {
    FrameSlot& slot = slots[slotIndex];
    const Vec3d origin = frame.camera.position;
    const bool solid = isSolidView(frame.view);

    gatherMeshes(); // before the instances, which append the records of skinned ones
    if (auto gathered = gatherInstances(frame, origin, slotIndex); !gathered) {
        return gathered;
    }
    if (auto posed = preparePoses(frame, slotIndex); !posed) {
        return posed;
    }
    if (auto gathered = gatherDecals(frame, origin); !gathered) {
        return gathered;
    }
    auto& instances = scratchInstances;
    const auto& tlasInstances = scratchTlasInstances;
    const auto& meshRecords = scratchMeshes;
    auto& materialRecords = scratchMaterials;
    auto& materialExtensions = scratchMaterialExtensions;
    auto& lights = scratchLights;
    gpu::FrameConstants constants{};
    gpu::SkyRecord skyRecord{};
    std::uint32_t toonKey = gpu::kNoToonKey;
    bool atmosphereMode = false;
    if (solid) {
        resetSolidLightingState();
    } else if (auto gathered =
                   gatherLitSceneData(frame, origin, constants, skyRecord, toonKey, atmosphereMode);
               !gathered) {
        return gathered;
    }
    const auto wrapped = [](double v) {
        return static_cast<float>(v - (std::floor(v / gpu::kWavePeriod) * gpu::kWavePeriod));
    };
    constants.waveOrigin = {wrapped(origin.x), wrapped(origin.z)};
    constants.waveTime = wrapped(frame.time);
    constants.waveStep = static_cast<float>(frame.timeStep);

    // Layout: FrameConstants | instances | meshes | materials | lights | ray lights | tasks | sky |
    // particles | decals | fog volumes | toon materials | mirrors | mirror lights. The emitter
    // table has a buffer of its own (FrameSlot::emitters).
    SceneLayout layout;
    std::uint64_t offset = alignUp(sizeof(gpu::FrameConstants), kSectionAlignment);
    const std::uint64_t nativeAt = offset; // The constants of NativeSurfaces.
    offset = alignUp(offset + sizeof(gpu::FrameConstants), kSectionAlignment);
    const auto section = [&](std::uint64_t bytes) {
        const std::uint64_t at = offset;
        offset = alignUp(offset + std::max<std::uint64_t>(bytes, 1), kSectionAlignment);
        return at;
    };
    layout.instances = section(instances.size() * sizeof(gpu::InstanceRecord));
    layout.meshes = section(meshRecords.size() * sizeof(gpu::MeshRecord));
    layout.materials = section(materialRecords.size() * sizeof(gpu::MaterialRecord));
    layout.materialExtensions = section(materialExtensions.size() * sizeof(gpu::MaterialExtension));
    layout.lights = section(lights.size() * sizeof(gpu::LightRecord));
    const std::uint64_t rayLightsAt = section(scratchRayLights.size() * sizeof(std::uint32_t));
    layout.cullItems = section(std::uint64_t{cullItemCount} * sizeof(gpu::CullItem));
    layout.drawSlots = section(std::uint64_t{drawSlotCount} * sizeof(gpu::DrawSlot));
    layout.sky = section(sizeof(gpu::SkyRecord));
    layout.particles = section(scratchParticles.size() * sizeof(gpu::ParticleRecord));
    const std::uint64_t decalsAt = section(scratchDecals.size() * sizeof(gpu::DecalRecord));
    const std::uint64_t fogVolumesAt =
        section(scratchFogVolumes.size() * sizeof(gpu::FogVolumeRecord));
    const std::uint64_t toonAt = section(scratchToonMaterials.size() * sizeof(gpu::ToonRecord));
    const std::uint64_t mirrorsAt = section(scratchMirrors.size() * sizeof(gpu::MirrorRecord));
    const std::uint64_t mirrorLightsAt =
        section(scratchMirrorLights.size() * sizeof(gpu::MirrorLight));
    const std::uint64_t traceInstancesAt =
        section(scratchTraceInstances.size() * sizeof(std::uint32_t));
    layout.size = offset;

    if (auto r = reserveBuffer(
            slot.scene, slot.sceneCapacity,
            rhi::BufferDesc{.size = layout.size,
                            // TransferSrc: cull_reset copies the draw slots.
                            .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc,
                            .location = rhi::MemoryLocation::Upload,
                            .category = rhi::MemoryCategory::Staging,
                            .debugName = "scene",
                            .concurrent = true});
        !r) {
        return r;
    }
    if (auto r = reserveBuffer(
            slot.drawSlots, slot.drawSlotsCapacity,
            // Phase 2 of the occlusion cull redraws the VisBuffer slots (occlusion.cpp).
            rhi::BufferDesc{
                .size = std::max(drawSlotCount + static_cast<std::uint32_t>(visDraws.size()), 1U) *
                        sizeof(gpu::DrawSlot),
                .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect |
                         rhi::BufferUsage::TransferDst,
                .category = rhi::MemoryCategory::Geometry,
                .debugName = "draw_slots"});
        !r) {
        return r;
    }
    if (auto r = reserveBuffer(
            slot.tasks, slot.tasksCapacity,
            rhi::BufferDesc{.size = std::max(taskCapacity * 2, 1U) * sizeof(gpu::TaskItem),
                            .usage = rhi::BufferUsage::Storage,
                            .category = rhi::MemoryCategory::Geometry,
                            .debugName = "tasks"});
        !r) {
        return r;
    }

    const auto instanceCount32 = static_cast<std::uint32_t>(instances.size());
    if (!solid) {
        if (auto r = reserveTlas(slot, instanceCount32); !r) {
            return r;
        }
    }

    // The native aspect: the internal extent is rounded to 8 px, so its pixels may be non-square.
    const float aspect =
        static_cast<float>(nativeExtent.width) / static_cast<float>(nativeExtent.height);
    // docs/rendering.md §7.1: shift the projection by -jitter internal pixels, so pixel p samples
    // the unjittered point p + 0.5 + jitter; the inverse shifts back. prevViewProjection stays
    // unjittered for motion.
    const Mat4 unjittered = viewProjection(frame.camera, origin, aspect);
    const Mat4 inverse = inverseViewProjection(frame.camera, aspect);
    const auto setPixels = [&](gpu::FrameConstants& of, platform::Extent pixels, gpu::Float2 by) {
        const float jx = -2.0F * by.x / static_cast<float>(pixels.width);
        const float jy = -2.0F * by.y / static_cast<float>(pixels.height);
        const Mat4 shift{{{{1, 0, 0, jx}, {0, 1, 0, jy}, {0, 0, 1, 0}, {0, 0, 0, 1}}}};
        const Mat4 unshift{{{{1, 0, 0, -jx}, {0, 1, 0, -jy}, {0, 0, 1, 0}, {0, 0, 0, 1}}}};
        const Mat4 vp = shift * unjittered;
        of.viewProjection = toGpu(vp);
        of.inverseViewProjection = toGpu(inverse * unshift);
        of.frustumPlanes = frustumPlanes(vp);
        of.extent = {pixels.width, pixels.height};
        of.jitter = by;
    };
    setPixels(constants, extent, jitter);
    constants.prevViewProjection = toGpu(viewProjection(frame.previousCamera, origin, aspect));
    constants.prevOriginDelta = toGpu(toCameraRelative(frame.previousCamera.position, origin));
    writeCacheCell(origin, constants);
    constants.eye = homogeneousEye(frame.camera);
    constants.orthographicDistance = orthographicDistance(frame.camera);
    const std::uint64_t base = device->bufferAddress(slot.scene);
    constants.instances = base + layout.instances;
    constants.traceInstances = base + traceInstancesAt;
    constants.meshes = base + layout.meshes;
    constants.materials = base + layout.materials;
    constants.materialExtensions = base + layout.materialExtensions;
    constants.bsdfLuts = device->bufferAddress(bsdfLuts);
    constants.lights = base + layout.lights;
    constants.rayLights = base + rayLightsAt;
    constants.rayLightCount = static_cast<std::uint32_t>(scratchRayLights.size());
    constants.tasks = device->bufferAddress(slot.tasks);
    constants.sky = base + layout.sky;
    constants.decals = base + decalsAt;
    constants.decalCount = static_cast<std::uint32_t>(scratchDecals.size());
    constants.mirrors = base + mirrorsAt;
    constants.mirrorLights = base + mirrorLightsAt;
    constants.fogVolumes = base + fogVolumesAt;
    constants.nativeExtent = {nativeExtent.width, nativeExtent.height};
    constants.prevInternalExtent = {prevInternalExtent.width, prevInternalExtent.height};
    constants.cameraHeight = static_cast<float>(origin.y);
    constants.lightCount = static_cast<std::uint32_t>(lights.size());
    constants.toonMaterials = base + toonAt;
    constants.toonKey = toonKey;
    toonPass = !solid && toonInView(constants);
    constants.frameIndex = frame.frameIndex;
    constants.giBlock = giBlock;
    if (solid) {
        constants.exposure = 1.0F;
        constants.exposureRatio = 1.0F;
    } else if (auto r = finalizeLitConstants(frame, slot, atmosphereMode, constants); !r) {
        return std::unexpected(r.error());
    }
    constants.linearSampler = device->samplerIndex(sampler);
    constants.clampSampler = device->samplerIndex(clampSampler);

    const std::span<std::byte> bytes = device->mappedBytes(slot.scene);
    std::memcpy(bytes.data(), &constants, sizeof(constants));
    if (nativeSurfaces) {
        setPixels(constants, nativeExtent, nativeJitter);
        std::memcpy(bytes.subspan(nativeAt).data(), &constants, sizeof(constants));
    }
    writeSection(bytes, layout.instances, std::span<const gpu::InstanceRecord>(instances));
    writeSection(bytes, layout.meshes, std::span<const gpu::MeshRecord>(meshRecords));
    writeSection(bytes, layout.materials, std::span<const gpu::MaterialRecord>(materialRecords));
    writeSection(bytes, layout.materialExtensions,
                 std::span<const gpu::MaterialExtension>(materialExtensions));
    writeSection(bytes, layout.lights, std::span<const gpu::LightRecord>(lights));
    writeSection(bytes, rayLightsAt, std::span<const std::uint32_t>(scratchRayLights));
    writeSection(bytes, layout.cullItems, std::span<const gpu::CullItem>(scratchCullItems));
    scratchDrawSlots.assign(
        drawSlotCount,
        gpu::DrawSlot{.groupCountX = 0, .groupCountY = 1, .groupCountZ = 1, .drawCount = 1});
    writeSection(bytes, layout.drawSlots, std::span<const gpu::DrawSlot>(scratchDrawSlots));
    writeSection(bytes, layout.sky, std::span<const gpu::SkyRecord>(&skyRecord, 1));
    writeSection(bytes, layout.particles, std::span<const gpu::ParticleRecord>(scratchParticles));
    writeSection(bytes, decalsAt, std::span<const gpu::DecalRecord>(scratchDecals));
    writeSection(bytes, fogVolumesAt, std::span<const gpu::FogVolumeRecord>(scratchFogVolumes));
    writeSection(bytes, toonAt, std::span<const gpu::ToonRecord>(scratchToonMaterials));
    writeSection(bytes, mirrorsAt, std::span<const gpu::MirrorRecord>(scratchMirrors));
    writeSection(bytes, mirrorLightsAt, std::span<const gpu::MirrorLight>(scratchMirrorLights));
    writeSection(bytes, traceInstancesAt, std::span<const std::uint32_t>(scratchTraceInstances));
    if (!solid) {
        writeSection(device->mappedBytes(slot.instanceStaging), 0,
                     std::span<const rhi::AccelerationStructureInstance>(tlasInstances));
    }

    scene = layout;
    instanceCount = instanceCount32;
    tlasInstanceCount = static_cast<std::uint32_t>(tlasInstances.size());
    frameAddress = base;
    nativeAddress = base + nativeAt;
    return {};
}

} // namespace kagami::renderer
