// SPDX-License-Identifier: Apache-2.0
// Light selection tables (docs/rendering.md §3.4, §4.1): a Vose alias table over the finite
// emitters (punctual and rect lights, emissive instances), weighted by power, and one per emissive
// mesh over its triangles, weighted by area, which its instances share. Directional lights and the
// sky are picked with fixed probabilities instead, so lumens and lux never share a table. The first
// table is rebuilt only when the emitter set or an area changes, the others when the emissive
// meshes do.

#include "renderer_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <numbers>
#include <numeric>
#include <span>
#include <unordered_map>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr float kDirectionalProbability = 0.25F;
constexpr float kSkyProbability = 0.15F;
/// Of the emissive instances, which follow the alias table in the frame slot's buffer.
constexpr std::uint64_t kInstanceAlignment = 64;
constexpr float kFiniteProbability = 1.0F - kDirectionalProbability - kSkyProbability;
/// Rec.709 luminance weights: material emission is stored in Rec.709 primaries.
constexpr std::array kRec709Luminance{0.2126F, 0.7152F, 0.0722F};

/// What all emitters share evenly on top of their power when one is drawn, as a part of the total
/// power.
constexpr double kEvenShare = 1.0 / 3.0;
/// How often such a share may exceed an emitter's own power: one that is scaled to nothing takes no
/// samples.
constexpr float kLargestLift = 1000.0F;

[[nodiscard]] float lightPower(const gpu::LightRecord& light) {
    switch (static_cast<gpu::LightType>(light.type)) {
    case gpu::LightType::Directional:
        return 0.0F; // Selected by kDirectionalProbability.
    case gpu::LightType::Spot:
        return light.intensity * light.solidAngle;
    case gpu::LightType::Rect: {
        const Vec3 t{light.tangent.x, light.tangent.y, light.tangent.z};
        const Vec3 b{light.bitangent.x, light.bitangent.y, light.bitangent.z};
        return kPi * light.intensity * 4.0F * length(t) * length(b);
    }
    }
    return 0.0F;
}

/// Luminance of an NEE-sampled emissive material, or 0 when NEE leaves it to BSDF hits: blended
/// and transmissive surfaces are not opaque emitters. A cut-out one is: samples that land in its
/// holes carry no light (`surfaceEmission`).
[[nodiscard]] float emitterLuminance(const gpu::MaterialRecord& m) {
    if ((m.flags & gpu::kMaterialAlphaModeMask) == gpu::kAlphaModeBlend ||
        (m.flags & gpu::kMaterialTransmission) != 0) {
        return 0.0F;
    }
    return std::max((m.emissive.x * kRec709Luminance[0]) + (m.emissive.y * kRec709Luminance[1]) +
                        (m.emissive.z * kRec709Luminance[2]),
                    0.0F);
}

[[nodiscard]] float emitterPower(const gpu::MaterialRecord& m, float area) {
    const float sides = (m.flags & gpu::kMaterialDoubleSided) != 0 ? 2.0F : 1.0F;
    return emitterLuminance(m) * sides * kPi * area;
}

[[nodiscard]] Vec3 linearPart(const gpu::Float3x4& m, const Vec3& v) {
    const auto row = [&](const gpu::Float4& r) { return (r.x * v.x) + (r.y * v.y) + (r.z * v.z); };
    return {row(m.rows[0]), row(m.rows[1]), row(m.rows[2])};
}

/// Vose's alias method over `weights` (Vose 1991), written into `entries`.
void buildAliasTable(std::span<const float> weights, double total,
                     std::vector<gpu::AliasEntry>& entries) {
    const auto n = static_cast<std::uint32_t>(weights.size());
    entries.assign(n, gpu::AliasEntry{});
    std::vector<double> scaled(n);
    std::vector<std::uint32_t> small;
    std::vector<std::uint32_t> large;
    for (std::uint32_t i = 0; i < n; ++i) {
        entries[i].pdf = static_cast<float>(weights[i] / total);
        entries[i].alias = i;
        scaled[i] = static_cast<double>(weights[i]) * static_cast<double>(n) / total;
        (scaled[i] < 1.0 ? small : large).push_back(i);
    }
    while (!small.empty() && !large.empty()) {
        const std::uint32_t s = small.back();
        small.pop_back();
        const std::uint32_t l = large.back();
        entries[s].threshold = static_cast<float>(scaled[s]);
        entries[s].alias = l;
        scaled[l] -= 1.0 - scaled[s];
        if (scaled[l] < 1.0) {
            large.pop_back();
            small.push_back(l);
        }
    }
    // Leftovers are 1 up to rounding.
    for (const std::uint32_t i : small) {
        entries[i].threshold = 1.0F;
    }
    for (const std::uint32_t i : large) {
        entries[i].threshold = 1.0F;
    }
}

/// The alias table over the mesh's triangles by object-space area, with what
/// approximateWorldArea() needs: the area and the area-weighted second moments of the normals.
[[nodiscard]] MeshEmitterWeights makeMeshWeights(const MeshResource& mesh) {
    MeshEmitterWeights result;
    std::vector<float> areas;
    areas.reserve(mesh.triangleCount);
    for (std::uint32_t t = 0; t < mesh.triangleCount; ++t) {
        const std::size_t base = static_cast<std::size_t>(t) * 3U;
        const Vec3& p0 = mesh.positions[mesh.indices[base]];
        const Vec3& p1 = mesh.positions[mesh.indices[base + 1]];
        const Vec3& p2 = mesh.positions[mesh.indices[base + 2]];
        const Vec3 a = cross(p1 - p0, p2 - p0) * 0.5F;
        const float area = length(a);
        areas.push_back(area);
        result.area += area;
        if (area > 0.0F) {
            result.moment[0] += static_cast<double>(a.x) * a.x / area;
            result.moment[1] += static_cast<double>(a.y) * a.y / area;
            result.moment[2] += static_cast<double>(a.z) * a.z / area;
            result.moment[3] += static_cast<double>(a.x) * a.y / area;
            result.moment[4] += static_cast<double>(a.x) * a.z / area;
            result.moment[5] += static_cast<double>(a.y) * a.z / area;
        }
    }
    if (result.area > 0.0) {
        buildAliasTable(areas, result.area, result.entries);
    } else {
        result.entries.resize(mesh.triangleCount);
    }
    return result;
}

/// The mesh's area under `transform`: exact when it stretches every triangle alike (uniform scale),
/// otherwise with the RMS of their stretches. The sampling pdfs use the same weight, so an
/// approximate one costs variance, not bias.
[[nodiscard]] float approximateWorldArea(const MeshEmitterWeights& mesh,
                                         const gpu::Float3x4& transform) {
    const Vec3 x = linearPart(transform, {1, 0, 0});
    const Vec3 y = linearPart(transform, {0, 1, 0});
    const Vec3 z = linearPart(transform, {0, 0, 1});
    const Vec3 cx = cross(y, z);
    const Vec3 cy = cross(z, x);
    const Vec3 cz = cross(x, y);
    const auto& m = mesh.moment;
    const double moment =
        (m[0] * dot(cx, cx)) + (m[1] * dot(cy, cy)) + (m[2] * dot(cz, cz)) +
        (2.0 * ((m[3] * dot(cx, cy)) + (m[4] * dot(cx, cz)) + (m[5] * dot(cy, cz))));
    return static_cast<float>(std::sqrt(std::max(mesh.area * moment, 0.0)));
}

/// Beyond the rounding of a rotation. The weights are only sampling probabilities, so a smaller
/// change needs no new table.
[[nodiscard]] bool areaChanged(float before, float now) {
    constexpr float kTolerance = 1e-3F;
    return std::abs(now - before) > kTolerance * before;
}

} // namespace

void Renderer::Impl::rebuildEmitterTable(std::span<const gpu::InstanceRecord> instanceRecords,
                                         std::span<const InstanceDesc> instanceDescs,
                                         std::span<const gpu::LightRecord> lights) {
    emitterTable.valid = true;
    ++emitterTable.rebuilds;
    auto& weights = emitterTable.weightScratch;
    weights.clear();
    emitterTable.instances.clear();
    emitterTable.areas.clear();
    std::unordered_map<std::uint32_t, std::uint32_t> shared;
    std::vector<MeshId> roster;
    std::uint32_t meshEntries = 0;
    double total = 0.0;
    for (const gpu::LightRecord& light : lights) {
        weights.push_back(lightPower(light));
        total += weights.back();
    }
    for (std::size_t i = 0; i < instanceRecords.size(); ++i) {
        const gpu::InstanceRecord& record = instanceRecords[i];
        if (record.emitter == gpu::kInvalidInstance) {
            continue;
        }
        MeshResource& mesh = *meshes.get(instanceDescs[i].mesh);
        const gpu::MaterialRecord& material = materials.get(instanceDescs[i].material)->record;
        if (!mesh.emitterWeights) {
            mesh.emitterWeights = makeMeshWeights(mesh);
            std::vector<Vec3>{}.swap(mesh.positions);
            std::vector<std::uint32_t>{}.swap(mesh.indices);
        }
        // Not by the record's mesh: skinned instances have one each.
        const auto [it, inserted] = shared.try_emplace(instanceDescs[i].mesh.index(), meshEntries);
        if (inserted) {
            roster.push_back(instanceDescs[i].mesh);
            meshEntries += mesh.triangleCount;
        }
        emitterTable.instances.push_back(
            gpu::EmissiveInstance{.instance = static_cast<std::uint32_t>(i),
                                  .firstTriangle = record.emitter,
                                  .meshEntries = it->second});
        emitterTable.areas.push_back(
            approximateWorldArea(*mesh.emitterWeights, record.objectToWorld));
        weights.push_back(emitterPower(material, emitterTable.areas.back()));
        total += weights.back();
    }
    if (roster != emitterTable.meshRoster) {
        emitterTable.meshRoster = std::move(roster);
        emitterTable.meshEntries.clear();
        emitterTable.meshEntries.reserve(meshEntries);
        for (const MeshId id : emitterTable.meshRoster) {
            const auto& cached = meshes.get(id)->emitterWeights;
            KAGAMI_ASSERT(cached.has_value(), "emissive mesh missing cached weights");
            const auto& entries = cached->entries;
            emitterTable.meshEntries.insert(emitterTable.meshEntries.end(), entries.begin(),
                                            entries.end());
        }
        emitterTable.meshTableDirty = true;
    }
    emitterTable.power = total;
    double squares = 0.0;
    for (const float w : weights) {
        squares += double{w} * w;
    }
    emitterTable.effectiveCount = squares > 0.0 ? total * total / squares : 0.0;
    if (total > 0.0) {
        // A small or dim emitter beside a surface is all of its light, however little its power: a
        // flower that opened between lamps was hardly ever drawn, and then stood for a thousand
        // samples.
        const auto shining = std::ranges::count_if(weights, [](float w) { return w > 0.0F; });
        const auto share = static_cast<float>(total * kEvenShare / static_cast<double>(shining));
        double sum = 0.0;
        for (float& w : weights) {
            w += std::min(share, kLargestLift * w);
            sum += w;
        }
        buildAliasTable(weights, sum, emitterTable.entries);
    } else {
        emitterTable.entries.assign(weights.size(), gpu::AliasEntry{});
    }
}

double Renderer::Impl::movingShare(std::span<const gpu::InstanceRecord> instanceRecords,
                                   std::span<const InstanceDesc> instanceDescs,
                                   std::span<const gpu::LightRecord> lights) const {
    double all = 0.0;
    double moving = 0.0;
    const auto add = [&](float power, const Vec3& position, bool moves) {
        constexpr float kLeastSquare =
            1.0F; // m^2: nearer, the camera says little of what it lights.
        const double light = double{power} / std::max(dot(position, position), kLeastSquare);
        all += light;
        moving += moves ? light : 0.0;
    };
    for (const gpu::LightRecord& light : lights) {
        const bool moves = light.changed != 0;
        if (light.type == static_cast<std::uint32_t>(gpu::LightType::Directional)) {
            continue; // Directional glide/step rate is folded in by trackLighting().
        }
        add(lightPower(light), {light.position.x, light.position.y, light.position.z}, moves);
    }
    for (std::size_t i = 0; i < emitterTable.instances.size(); ++i) {
        const std::uint32_t instance = emitterTable.instances[i].instance;
        const gpu::InstanceRecord& record = instanceRecords[instance];
        const MeshResource& mesh = *meshes.get(instanceDescs[instance].mesh);
        const auto& rows = record.objectToWorld.rows;
        const Vec3 center = linearPart(record.objectToWorld, mesh.boundsCenter) +
                            Vec3{rows[0].w, rows[1].w, rows[2].w};
        bool moves = false;
        if ((record.flags & gpu::kInstanceMoving) != 0) {
            if (mesh.skin) {
                moves = true;
            } else {
                const auto& prev = record.prevObjectToWorld.rows;
                const Vec3 prevCenter = linearPart(record.prevObjectToWorld, mesh.boundsCenter) +
                                        Vec3{prev[0].w, prev[1].w, prev[2].w};
                moves = length(center - prevCenter) > 1e-4F;
            }
        }
        add(emitterPower(materials.get(instanceDescs[instance].material)->record,
                         emitterTable.areas[i]),
            center, moves);
    }
    return all > 0.0 ? moving / all : 0.0;
}

void Renderer::Impl::buildEmitters(std::span<gpu::InstanceRecord> instanceRecords,
                                   std::span<const InstanceDesc> instanceDescs,
                                   std::span<const gpu::LightRecord> lights, bool sky,
                                   gpu::FrameConstants& constants) {
    // The key holds what a light id names and its power, except for the areas: those change only
    // the weights, and an instance added before an emitter only the index the table looks up.
    auto& keyBytes = emitterTable.keyScratch;
    keyBytes.clear();
    const auto add = [&keyBytes](const auto& value) {
        const auto bytes = std::as_bytes(std::span(&value, 1));
        keyBytes.insert(keyBytes.end(), bytes.begin(), bytes.end());
    };
    for (const gpu::LightRecord& light : lights) {
        add(light.type);
        add(light.intensity);
        add(light.solidAngle);
        if (light.type == static_cast<std::uint32_t>(gpu::LightType::Rect)) {
            add(light.tangent); // Spot frames rotate freely without changing the table.
            add(light.bitangent);
        }
    }
    bool stale = !emitterTable.valid;
    std::size_t emissive = 0;
    std::uint32_t triangleCount = 0;
    for (std::size_t i = 0; i < instanceRecords.size(); ++i) {
        gpu::InstanceRecord& record = instanceRecords[i];
        record.emitter = gpu::kInvalidInstance;
        const MaterialGpu* material = materials.get(instanceDescs[i].material);
        const MeshResource& mesh = *meshes.get(instanceDescs[i].mesh);
        const std::uint32_t meshTriangles = mesh.triangleCount;
        if ((record.flags & gpu::kInstanceLightProxy) != 0 ||
            emitterLuminance(material->record) <= 0.0F || meshTriangles == 0) {
            continue;
        }
        record.emitter = triangleCount;
        triangleCount += meshTriangles;
        add(instanceDescs[i].mesh.packed()); // not the index alone, which a new mesh reuses
        add(material->record.emissive);
        add(material->record.flags);
        // A mesh without weights is new to the table, so the key differs.
        stale = stale || !mesh.emitterWeights || emissive >= emitterTable.instances.size() ||
                emitterTable.instances[emissive].instance != i ||
                areaChanged(emitterTable.areas[emissive],
                            approximateWorldArea(*mesh.emitterWeights, record.objectToWorld));
        ++emissive;
    }
    const std::uint64_t key = hash64(std::span<const std::byte>(keyBytes));
    const double before = emitterTable.power;
    if (stale || key != emitterTable.key) {
        rebuildEmitterTable(instanceRecords, instanceDescs, lights);
        emitterTable.key = key;
    }

    // Rebuilds for emitters that only came or went by index leave it as it was.
    constexpr double kPowerTolerance = 1e-3;
    const double lastChange =
        std::exchange(emitterTable.powerChange, std::abs(emitterTable.power - before));
    emitterTable.powerChanged = emitterTable.powerChange > kPowerTolerance * before;
    // A lamp that grows or fades changes about as much in every frame.
    constexpr double kSwitchRatio = 4.0;
    emitterTable.powerSwitched =
        emitterTable.powerChanged && emitterTable.powerChange > kSwitchRatio * lastChange;
    double changed = 0.0;
    for (const gpu::LightRecord& light : lights) {
        changed += light.changed != 0 ? double{lightPower(light)} : 0.0;
    }
    const double most = std::max(emitterTable.power, before);
    emitterTable.changedShare =
        most > 0.0 ? std::max(emitterTable.powerChange, changed) / most : 0.0;
    emitterTable.movingShare = std::max(movingShare(instanceRecords, instanceDescs, lights),
                                        most > 0.0 ? emitterTable.powerChange / most : 0.0);

    const auto directional =
        static_cast<std::uint32_t>(std::ranges::count_if(lights, [](const gpu::LightRecord& l) {
            return l.type == static_cast<std::uint32_t>(gpu::LightType::Directional);
        }));
    const float pDirectional = directional > 0 ? kDirectionalProbability : 0.0F;
    const float pSky = sky ? kSkyProbability : 0.0F;
    const float pFinite = emitterTable.power > 0.0 ? kFiniteProbability : 0.0F;
    const float sum = pDirectional + pSky + pFinite;
    const float norm = sum > 0.0F ? 1.0F / sum : 0.0F;
    constants.emitterCount = static_cast<std::uint32_t>(emitterTable.entries.size());
    constants.directionalCount = directional;
    constants.directionalProbability = pDirectional * norm;
    constants.skyProbability = pSky * norm;
    constants.finiteProbability = pFinite * norm;
}

std::vector<std::byte> environmentTable(std::span<const float> weights) {
    KAGAMI_ASSERT(weights.size() ==
                      std::size_t{gpu::kEnvironmentTableWidth} * gpu::kEnvironmentTableHeight,
                  "one weight per cell");
    std::vector<gpu::AliasEntry> entries;
    buildAliasTable(weights, std::accumulate(weights.begin(), weights.end(), 0.0), entries);
    std::vector<float> texels;
    texels.reserve(entries.size() * 4);
    constexpr double kRow = std::numbers::pi / gpu::kEnvironmentTableHeight;
    constexpr double kColumn = 2.0 * std::numbers::pi / gpu::kEnvironmentTableWidth;
    for (std::uint32_t i = 0; i < entries.size(); ++i) {
        const std::uint32_t row = i / gpu::kEnvironmentTableWidth;
        const double solidAngle = (std::cos(row * kRow) - std::cos((row + 1) * kRow)) * kColumn;
        const gpu::AliasEntry& entry = entries[i];
        texels.insert(texels.end(), {entry.threshold, static_cast<float>(entry.alias),
                                     static_cast<float>(entry.pdf / solidAngle), 0.0F});
    }
    const std::span<const std::byte> bytes = std::as_bytes(std::span(texels));
    return {bytes.begin(), bytes.end()};
}

std::uint64_t lightKey(const LightDesc& l) {
    std::uint64_t key = 0;
    const auto add = [&key](const auto& value) {
        key = hash64(std::as_bytes(std::span(&value, 1)), key);
    };
    // Field by field: LightDesc has padding, whose bytes are unspecified.
    add(l.type);
    add(l.placement.position.x);
    add(l.placement.position.y);
    add(l.placement.position.z);
    add(l.placement.rotation);
    add(l.intensity);
    add(l.color);
    add(l.innerConeAngle);
    add(l.outerConeAngle);
    add(l.size);
    add(l.radius);
    add(l.profile);
    add(l.profileSolidAngle);
    add(l.gobo);
    add(l.angularRadius);
    add(l.sun);
    add(l.toonKey);
    return key;
}

bool lightsGlide(std::span<const LightDesc> before, std::span<const LightDesc> now) {
    constexpr float kMaxDistance = 0.1F; // Meters per frame.
    constexpr float kMaxAngle = 5.0F * kPi / 180.0F;
    constexpr float kMaxIntensityRatio = 1.25F;
    // |q0 . q1| is the cosine of half the angle between two rotations.
    const float minDot = std::cos(0.5F * kMaxAngle);
    return std::ranges::equal(before, now, [&](const LightDesc& a, const LightDesc& b) {
        LightDesc moved = a;
        moved.placement = b.placement;
        const float smallStep = a.type == LightType::Directional ? 500.0F : 0.5F;
        const bool smoothIntensity = a.intensity == b.intensity ||
                                     std::abs(b.intensity - a.intensity) <= smallStep ||
                                     (a.intensity > 0.0F && b.intensity > 0.0F &&
                                      std::max(a.intensity, b.intensity) <=
                                          kMaxIntensityRatio * std::min(a.intensity, b.intensity));
        if (smoothIntensity) {
            moved.intensity = b.intensity;
        }
        const Vec3 step = toCameraRelative(b.placement.position, a.placement.position);
        const Quat& p = a.placement.rotation;
        const Quat& q = b.placement.rotation;
        const float turn = std::abs((p.x * q.x) + (p.y * q.y) + (p.z * q.z) + (p.w * q.w));
        return lightKey(moved) == lightKey(b) && length(step) <= kMaxDistance && turn >= minDot;
    });
}

std::uint64_t lightingKey(std::span<const std::uint64_t> lightKeys,
                          const EnvironmentDesc& environment) {
    std::uint64_t key = hash64(std::as_bytes(lightKeys));
    const auto add = [&key](const auto& value) {
        key = hash64(std::as_bytes(std::span(&value, 1)), key);
    };
    add(environment.mode);
    add(environment.radiance);
    add(environment.map);
    add(environment.table);
    add(environment.scale);
    add(environment.rotation);
    return key;
}

Result<void> Renderer::Impl::uploadEmitterMeshes() {
    if (!emitterTable.meshTableDirty) {
        return {};
    }
    rhi::BufferHandle next{};
    const std::span<const gpu::AliasEntry> entries(emitterTable.meshEntries);
    if (!entries.empty()) {
        const std::uint64_t size = entries.size_bytes();
        auto target = device->createBuffer(
            rhi::BufferDesc{.size = size,
                            .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
                            .location = rhi::MemoryLocation::Device,
                            .category = rhi::MemoryCategory::Geometry,
                            .debugName = "emitter_mesh_table",
                            .concurrent = true});
        if (!target) {
            return std::unexpected(target.error());
        }
        // Already in a frame: do not use createStaging(), whose OOM fallback starts a frame.
        auto staging =
            device->createBuffer(rhi::BufferDesc{.size = size,
                                                 .usage = rhi::BufferUsage::TransferSrc,
                                                 .location = rhi::MemoryLocation::Upload,
                                                 .category = rhi::MemoryCategory::Staging,
                                                 .debugName = "emitter_mesh_table_staging"});
        if (!staging) {
            device->destroyBuffer(*target);
            return std::unexpected(staging.error());
        }
        std::ranges::copy(std::as_bytes(entries), device->mappedBytes(*staging).begin());
        pendingBuffers.push_back(
            PendingBuffer{.staging = *staging,
                          .target = *target,
                          .regions = {PendingBuffer::Region{.from = *staging, .size = size}},
                          .kind = PendingBuffer::Kind::EmitterTable});
        next = *target;
    }
    // A failed frame can leave the prior table queued, but not yet submitted.
    if (emitterTable.meshTable.isValid()) {
        const auto prior =
            std::ranges::find(pendingBuffers, emitterTable.meshTable, &PendingBuffer::target);
        if (prior != pendingBuffers.end()) {
            releasePendingBuffer(*prior);
            pendingBuffers.erase(prior);
        }
        device->destroyBuffer(emitterTable.meshTable);
    }
    emitterTable.meshTable = next;
    emitterTable.meshTableDirty = false;
    return {};
}

Result<void> Renderer::Impl::writeEmitters(FrameSlot& slot, gpu::FrameConstants& constants) {
    if (auto uploaded = uploadEmitterMeshes(); !uploaded) {
        return uploaded;
    }
    const std::uint64_t entryBytes =
        alignUp(std::max<std::uint64_t>(emitterTable.entries.size() * sizeof(gpu::AliasEntry), 1),
                kInstanceAlignment);
    const rhi::BufferHandle previousEmitters = slot.emitters;
    if (auto r = reserveBuffer(
            slot.emitters, slot.emittersCapacity,
            rhi::BufferDesc{.size = entryBytes +
                                    std::max<std::uint64_t>(emitterTable.instances.size() *
                                                                sizeof(gpu::EmissiveInstance),
                                                            1),
                            .usage = rhi::BufferUsage::Storage,
                            .location = rhi::MemoryLocation::Upload,
                            .category = rhi::MemoryCategory::Staging,
                            .debugName = "emitters"});
        !r) {
        return r;
    }
    if (slot.emitters != previousEmitters || slot.emittersRebuild != emitterTable.rebuilds) {
        const std::span<std::byte> emitterBytes = device->mappedBytes(slot.emitters);
        std::ranges::copy(std::as_bytes(std::span(emitterTable.entries)), emitterBytes.begin());
        std::ranges::copy(std::as_bytes(std::span(emitterTable.instances)),
                          emitterBytes.subspan(entryBytes).begin());
        slot.emittersRebuild = emitterTable.rebuilds;
    }
    constants.emitters = device->bufferAddress(slot.emitters);
    constants.emissiveInstances = constants.emitters + entryBytes;
    constants.meshEmitters =
        emitterTable.meshTable.isValid() ? device->bufferAddress(emitterTable.meshTable) : 0;
    return {};
}

} // namespace kagami::renderer
