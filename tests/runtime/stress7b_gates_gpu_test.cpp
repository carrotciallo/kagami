// SPDX-License-Identifier: Apache-2.0
// Phase 7b view gates on the cooked Stress-7b scene (docs/geometry.md §9): G-cull (two-phase
// occlusion leaves the VisBuffer unchanged) and G-lod (cluster LOD at 1 px against level 0). The
// views are the first five `teleport` cuts. The cook is excluded from ALL; without it the cases
// pass with a message (build target kagami_stress7b_assets).

#include "denoise_gate.hpp"
#include "ldr_flip_rgba.hpp"
#include "mirror0_assets.hpp"
#include "renderer_fixtures.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;
using runtime::Registry;

constexpr platform::Extent kExtent{.width = 1920, .height = 1080};
constexpr std::size_t kViews = 5;

/// Stress-7b does not fit the 8 GB tier until B4/B5 and #251: geometry, textures and acceleration
/// structures exceed it, and the emitter table takes 1.15 GB of Staging per frame slot. The load
/// queues 5.3 GB of staging (with the B4 BLAS LOD index lists) that the first frame still holds
/// when it adds the emitter table; #237 flushes a load only once Staging is full.
[[nodiscard]] rhi::DeviceDesc stressDevice() {
    auto budgets = rhi::k12GbMemoryBudgets;
    const auto set = [&budgets](rhi::MemoryCategory category, std::uint64_t mib) {
        budgets.at(static_cast<std::size_t>(category)) = mib << 20U;
    };
    set(rhi::MemoryCategory::Geometry, 4096);
    set(rhi::MemoryCategory::Textures, 4096);
    set(rhi::MemoryCategory::AccelerationStructures, 2048);
    set(rhi::MemoryCategory::Staging, 7168);
    return {.memoryBudgets = budgets};
}

/// Loads a cooked scene into the fixture's renderer and asset library.
using SceneLoader = Registry (*)(renderer::Renderer&, runtime::AssetLibrary&);

/// A loaded world rendered through the FrameBuilder from fixed views.
struct SceneFixture : RendererFixture {
    runtime::AssetLibrary assets;
    runtime::World world;
    runtime::FrameBuilder builder;

    SceneFixture(rhi::DeviceDesc desc, SceneLoader load)
        : RendererFixture(desc),
          world(value(runtime::World::create(load(*renderer, assets)), "World::create")),
          builder(value(runtime::FrameBuilder::create(*renderer), "FrameBuilder")) {}

    /// Renders `frames` frames from a history reset at `view`; readbacks on the last one.
    [[nodiscard]] renderer::FrameReadback render(const renderer::CameraDesc& view,
                                                 Readback readbacks, std::uint32_t frames,
                                                 bool occlusion, float lodPixels) {
        for (std::uint32_t i = 0; i < frames; ++i) {
            unwrap(device->beginFrame(), "beginFrame");
            renderer::FrameDesc frame = value(builder.build(world, assets, *renderer), "build");
            frame.camera = view;
            frame.previousCamera = view;
            frame.frameIndex = i;
            frame.resetHistory = i == 0;
            frame.occlusionCulling = occlusion;
            frame.lodPixels = lodPixels;
            unwrap(renderer->renderFrame(
                       frame, {.extent = kExtent,
                               .readbacks = i + 1 == frames ? readbacks : Readback::None}),
                   "renderFrame");
        }
        return value(renderer->readback(), "readback");
    }
};

/// The Stress-7b cook, or nullopt with a message when it was not built.
[[nodiscard]] std::optional<std::filesystem::path> stressCook() {
    std::filesystem::path dir = KAGAMI_STRESS7B_ASSET_DIR;
    if (!std::filesystem::exists(dir / "manifest.bin")) {
        MESSAGE("Stress-7b is not cooked; build kagami_stress7b_assets to run this gate");
        return std::nullopt;
    }
    return dir;
}

[[nodiscard]] Registry loadStress(renderer::Renderer& renderer, runtime::AssetLibrary& assets) {
    assets = value(runtime::AssetLibrary::open(KAGAMI_STRESS7B_ASSET_DIR), "AssetLibrary::open");
    const runtime::cooked::ManifestEntry* entry = assets.manifest().findByName("stress7b");
    REQUIRE(entry != nullptr);
    return value(assets.loadScene(renderer, entry->guid), "loadScene");
}

[[nodiscard]] Registry loadRoom(renderer::Renderer& renderer, runtime::AssetLibrary& assets) {
    return loadMirror0(renderer, assets);
}

/// The first kViews cuts of the `teleport` camera path.
[[nodiscard]] std::vector<renderer::CameraDesc> stressViews(const std::filesystem::path& dir) {
    const auto bytes = value(platform::readFile(dir / "stress7b.cameras.json"), "cameras");
    std::string text(bytes.size(), '\0');
    std::memcpy(text.data(), bytes.data(), bytes.size());
    const auto cuts = value(runtime::readCameraPath(text, "teleport"), "teleport path");
    REQUIRE(cuts.size() >= kViews);
    std::vector<renderer::CameraDesc> views;
    views.reserve(kViews);
    for (std::size_t v = 0; v < kViews; ++v) {
        views.push_back({.position = cuts[v].position,
                         .rotation = cuts[v].rotation,
                         .verticalFov = cuts[v].verticalFov,
                         .ev100 = cuts[v].ev100});
    }
    return views;
}

/// The `spin` camera path: kSpins loops of kSpinFrames frames, 360 degrees in place each.
constexpr std::size_t kSpins = 3;
constexpr std::size_t kSpinFrames = 240;

[[nodiscard]] std::vector<renderer::CameraDesc> spinPath(const std::filesystem::path& dir) {
    const auto bytes = value(platform::readFile(dir / "stress7b.cameras.json"), "cameras");
    std::string text(bytes.size(), '\0');
    std::memcpy(text.data(), bytes.data(), bytes.size());
    const auto frames = value(runtime::readCameraPath(text, "spin"), "spin path");
    REQUIRE(frames.size() == kSpins * kSpinFrames);
    std::vector<renderer::CameraDesc> cameras;
    cameras.reserve(frames.size());
    for (const runtime::Camera& c : frames) {
        cameras.push_back({.position = c.position,
                           .rotation = c.rotation,
                           .verticalFov = c.verticalFov,
                           .ev100 = c.ev100});
    }
    return cameras;
}

/// G-cull for one view: occlusion off and on, from a reset and once phase 1 has last frame's
/// visibility words. Bit-identical VisBuffer and depth, fewer meshlets drawn.
///
/// GpuStats::drawnMeshlets after the last frame is that of frame kFrames - 1 - kFramesInFlight.
/// In the fixture's first run with occlusion on, frame 1 still drew every meshlet (Stress-7b view
/// 0: 42077 both ways, #253), so the count comes from frame kFramesInFlight + 1.
void checkCull(SceneFixture& f, const renderer::CameraDesc& view, bool occludes) {
    constexpr auto kReadbacks = Readback::Visibility | Readback::Depth;
    constexpr std::uint32_t kFrames = (2 * rhi::kFramesInFlight) + 2;
    const auto off = f.render(view, kReadbacks, kFrames, false, 1.0F);
    const std::uint32_t drawnOff = f.renderer->stats().drawnMeshlets;
    const auto on = f.render(view, kReadbacks, kFrames, true, 1.0F);
    const std::uint32_t drawnOn = f.renderer->stats().drawnMeshlets;
    CAPTURE(drawnOff);
    CAPTURE(drawnOn);
    if (occludes) {
        CHECK(drawnOn < drawnOff);
    } else {
        CHECK(drawnOn <= drawnOff);
    }
    CHECK(on.visibility == off.visibility);
    CHECK(on.depth == off.depth);
}

[[nodiscard]] bool covered(const renderer::FrameReadback& r, std::size_t x, std::size_t y) {
    return r.visibility[((y * r.width) + x) * 2] != gpu::kInvalidInstance;
}

/// The cooked mesh behind renderer mesh `id`, read again from the cook.
[[nodiscard]] runtime::CookedMesh cookedMesh(const std::filesystem::path& dir,
                                             const runtime::AssetLibrary& assets,
                                             renderer::MeshId id) {
    const auto read = [&](const Guid& guid) {
        const runtime::cooked::ManifestEntry* entry = assets.manifest().find(guid);
        REQUIRE(entry != nullptr);
        return value(platform::readFile(dir / std::string(entry->path.data())), "readFile");
    };
    for (const runtime::Asset& asset : assets.assets()) {
        for (std::size_t p = 0; p < asset.parts.size(); ++p) {
            if (asset.parts[p].mesh != id) {
                continue;
            }
            const auto model = value(runtime::readCookedModel(read(asset.guid)), "readCookedModel");
            return value(runtime::readCookedMesh(read(model.parts[p].mesh)), "readCookedMesh");
        }
    }
    FAIL("mesh not in the asset library");
    return {};
}

/// One instance's cluster cut at τ, replayed on the CPU as the task shader selects it
/// (visbuffer.slang clusterSelected), with its triangles in camera-relative world space.
struct CutReplay {
    std::set<std::uint32_t> clusters;
    std::vector<std::array<Vec3, 3>> triangles;
};

[[nodiscard]] CutReplay replayCut(const runtime::CookedMesh& mesh,
                                  const renderer::InstanceDesc& instance,
                                  const renderer::CameraDesc& view, float lodPixels) {
    const renderer::Placement& at = instance.current;
    const Vec3 origin = toCameraRelative(at.position, view.position);
    const auto toView = [&](const Vec3& p) {
        return rotate(at.rotation, Vec3{p.x * at.scale.x, p.y * at.scale.y, p.z * at.scale.z}) +
               origin;
    };
    const float scale =
        std::max({std::abs(at.scale.x), std::abs(at.scale.y), std::abs(at.scale.z)});
    const float k = static_cast<float>(kExtent.height) /
                    (2.0F * std::tan(0.5F * view.verticalFov) * lodPixels) * scale;
    const auto distance = [&](const Vec3& center, float radius) {
        return std::max(length(toView(center)) - (radius * scale), view.nearPlane);
    };
    CutReplay cut;
    for (std::uint32_t i = 0; i < mesh.clusters.size(); ++i) {
        const runtime::cooked::Cluster& c = mesh.clusters[i];
        if (c.error * k > distance(c.center, c.radius) ||
            c.parentError * k <= distance(c.parentCenter, c.parentRadius)) {
            continue;
        }
        cut.clusters.insert(i);
        const gpu::Meshlet& m = mesh.meshlets.meshlets[i];
        for (std::uint32_t t = 0; t < m.triangleCount; ++t) {
            const std::uint32_t packed = mesh.meshlets.triangles[m.triangleOffset + t];
            std::array<Vec3, 3> triangle;
            for (std::uint32_t e = 0; e < 3; ++e) {
                const std::uint32_t local = (packed >> (8U * e)) & 0xffU;
                const gpu::Float3 p =
                    mesh.vertices[mesh.meshlets.vertices[m.vertexOffset + local]].position;
                triangle.at(e) = toView({p.x, p.y, p.z});
            }
            cut.triangles.push_back(triangle);
        }
    }
    return cut;
}

/// Whether any triangle of `cut`, front- or back-facing, covers pixel (x, y): rays through its
/// centre and four points ±0.25 px around it, which also span the Temporal jitter.
[[nodiscard]] bool cutCovers(const CutReplay& cut, const renderer::CameraDesc& view, std::size_t x,
                             std::size_t y) {
    constexpr std::array<std::array<float, 2>, 5> kOffsets{
        {{0.5F, 0.5F}, {0.25F, 0.25F}, {0.75F, 0.25F}, {0.25F, 0.75F}, {0.75F, 0.75F}}};
    constexpr float kSlack = -1e-5F; // barycentric slack, so rays along shared edges hit
    const float h = std::tan(0.5F * view.verticalFov);
    const float aspect = static_cast<float>(kExtent.width) / static_cast<float>(kExtent.height);
    for (const auto& [ox, oy] : kOffsets) {
        const Vec3 d =
            rotate(view.rotation,
                   Vec3{((2.0F * (static_cast<float>(x) + ox) / static_cast<float>(kExtent.width)) -
                         1.0F) *
                            h * aspect,
                        (1.0F - (2.0F * (static_cast<float>(y) + oy) /
                                 static_cast<float>(kExtent.height))) *
                            h,
                        -1.0F});
        for (const auto& [a, b, c] : cut.triangles) {
            // Möller-Trumbore from the camera at the origin, both faces.
            const Vec3 e1 = b - a;
            const Vec3 e2 = c - a;
            const Vec3 pv = cross(d, e2);
            const float det = dot(e1, pv);
            if (det == 0.0F) {
                continue;
            }
            const Vec3 tv = -a;
            const float u = dot(tv, pv) / det;
            const Vec3 qv = cross(tv, e1);
            const float v = dot(d, qv) / det;
            if (u >= kSlack && v >= kSlack && u + v <= 1.0F - kSlack && dot(e2, qv) / det > 0.0F) {
                return true;
            }
        }
    }
    return false;
}

struct CrackCount {
    std::uint32_t inside = 0; ///< Pixels inside the level-0 coverage eroded by 1 px.
    std::uint32_t folds = 0;  ///< Of those, empty at 1 px but covered by the replayed cut.
    std::uint32_t cracks = 0; ///< Empty at 1 px and not covered by the replayed cut.
};

/// G-lod's crack test for one view (docs/geometry.md §9).
[[nodiscard]] CrackCount
countCracks(const std::filesystem::path& dir, const runtime::AssetLibrary& assets,
            const renderer::FrameDesc& frame, const renderer::CameraDesc& view,
            const renderer::FrameReadback& level0, const renderer::FrameReadback& lod) {
    CrackCount count;
    std::map<std::uint32_t, CutReplay> cuts;
    for (std::size_t y = 1; y + 1 < kExtent.height; ++y) {
        for (std::size_t x = 1; x + 1 < kExtent.width; ++x) {
            if (!covered(level0, x, y) || !covered(level0, x - 1, y) ||
                !covered(level0, x + 1, y) || !covered(level0, x, y - 1) ||
                !covered(level0, x, y + 1)) {
                continue;
            }
            ++count.inside;
            if (covered(lod, x, y)) {
                continue;
            }
            const std::uint32_t instance = level0.visibility[((y * kExtent.width) + x) * 2];
            auto [cut, added] = cuts.try_emplace(instance);
            if (added) {
                const renderer::InstanceDesc& desc = frame.instances[instance];
                cut->second = replayCut(cookedMesh(dir, assets, desc.mesh), desc, view, 1.0F);
            }
            const bool fold = cutCovers(cut->second, view, x, y);
            count.folds += fold ? 1U : 0U;
            count.cracks += fold ? 0U : 1U;
        }
    }
    // The replay is only evidence if it is the GPU's cut: every cluster the 1 px render shows of a
    // replayed instance is in it.
    for (std::size_t p = 0; p < lod.visibility.size(); p += 2) {
        const auto cut = cuts.find(lod.visibility[p]);
        if (cut != cuts.end()) {
            const std::uint32_t cluster = lod.visibility[p + 1] >> gpu::kTriangleBits;
            CAPTURE(cluster);
            REQUIRE(cut->second.clusters.contains(cluster));
        }
    }
    return count;
}

} // namespace

TEST_CASE("G-cull: Stress-7b views match with occlusion culling on and off" *
          doctest::test_suite("stress")) {
    const auto dir = stressCook();
    if (!dir) {
        return;
    }
    SceneFixture f(stressDevice(), loadStress);
    const auto views = stressViews(*dir);
    for (std::size_t v = 0; v < views.size(); ++v) {
        CAPTURE(v);
        checkCull(f, views[v], true);
    }
}

TEST_CASE("G-cull: the A4 room view matches with occlusion culling on and off" *
          doctest::test_suite("stress")) {
    // At 1 px the room draws only 45 meshlets and occlusion culls none of them, also once phase 1
    // has words (#253). This view requires only that no more are drawn.
    SceneFixture f({}, loadRoom);
    const runtime::Camera& room = f.world.camera();
    checkCull(f,
              {.position = room.position,
               .rotation = room.rotation,
               .verticalFov = room.verticalFov,
               .ev100 = room.ev100},
              false);
}

TEST_CASE("G-lod: Stress-7b views at 1 px match level 0 without cracks" *
          doctest::test_suite("stress")) {
    // docs/geometry.md §9: 256 Temporal frames at 1080p, mean LDR-FLIP <= 0.02 (to calibrate).
    // Crack test, over every view rather than one rock: a pixel inside the level-0 coverage eroded
    // by 1 px that the 1 px render leaves empty is a crack unless the instance's cut, replayed on
    // the CPU, covers it. A covered one is a fold: at grazing view the coarse surface of a
    // single-sided mesh faces away there and is culled, within the error the cut accepts (#253).
    constexpr double kFlip = 0.02;
    constexpr std::uint32_t kFrames = 256;
    const auto dir = stressCook();
    if (!dir) {
        return;
    }
    SceneFixture f(stressDevice(), loadStress);
    const auto views = stressViews(*dir);
    const renderer::FrameDesc frame =
        value(f.builder.build(f.world, f.assets, *f.renderer), "build");
    constexpr auto kReadbacks = Readback::Display | Readback::Visibility;
    for (std::size_t v = 0; v < views.size(); ++v) {
        CAPTURE(v);
        const auto level0 = f.render(views[v], kReadbacks, kFrames, true, 0.0F);
        const auto lod = f.render(views[v], kReadbacks, kFrames, true, 1.0F);
        const double flip =
            meanFlip(displayBytes(level0), displayBytes(lod), kExtent.width, kExtent.height);
        const CrackCount count = countCracks(*dir, f.assets, frame, views[v], level0, lod);
        MESSAGE("view " << v << " mean FLIP " << flip << ", " << count.folds << " folds and "
                        << count.cracks << " cracks in " << count.inside << " px");
        CHECK(flip <= kFlip);
        CHECK(count.cracks == 0);
    }
}

namespace {

/// One G-rotate spin: the displays sampled every `flipEvery` frames, and with residency on the
/// frames whose TLAS residency differs from the one after the warm-up.
struct SpinRun {
    std::vector<std::vector<std::uint8_t>> displays;
    std::vector<std::uint8_t> tiers; ///< GpuStats::blasLods after the warm-up.
    std::uint32_t changed = 0;
    double tlasMs = 0.0;        ///< Mean build_tlas time over the spin.
    std::vector<double> blasMs; ///< build_blas times (the warm-up's BLAS LOD builds).
    std::uint64_t asBytes = 0;  ///< AccelerationStructures memory after the spin.
};

/// Pass `name` of the frame `stats` times, milliseconds, or nullopt when it did not run.
[[nodiscard]] std::optional<double> passMs(const renderer::GpuStats& stats, std::string_view name,
                                           double nsPerTick) {
    const auto pass = std::ranges::find(stats.passes, name, &rg::PassTiming::name);
    if (pass == stats.passes.end()) {
        return std::nullopt;
    }
    return static_cast<double>(pass->end - pass->begin) * nsPerTick * 1e-6;
}

[[nodiscard]] SpinRun runSpin(SceneFixture& f, renderer::FrameDesc frame,
                              std::span<const renderer::CameraDesc> cameras, std::uint32_t warmup,
                              std::size_t flipEvery) {
    const double nsPerTick = f.device->timestampPeriod();
    SpinRun run;
    std::uint32_t timed = 0;
    for (std::uint32_t i = 0; i < warmup + cameras.size(); ++i) {
        const std::size_t k = i < warmup ? 0 : i - warmup;
        const bool sampled = i >= warmup && k % flipEvery == 0;
        unwrap(f.device->beginFrame(), "beginFrame");
        frame.camera = cameras[k];
        frame.previousCamera = cameras[k == 0 ? 0 : k - 1];
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.renderer->renderFrame(
                   frame,
                   {.extent = kExtent, .readbacks = sampled ? Readback::Display : Readback::None}),
               "renderFrame");
        if (sampled) {
            run.displays.push_back(displayBytes(value(f.renderer->readback(), "readback")));
        }
        const renderer::GpuStats stats = f.renderer->stats();
        if (const auto ms = passMs(stats, "build_blas", nsPerTick)) {
            run.blasMs.push_back(*ms);
        }
        if (i + 1 < warmup) {
            continue;
        }
        if (i + 1 == warmup) {
            run.tiers = stats.blasLods;
            continue;
        }
        run.changed += stats.blasLods == run.tiers ? 0U : 1U;
        if (const auto ms = passMs(stats, "build_tlas", nsPerTick)) {
            run.tlasMs += *ms;
            ++timed;
        }
    }
    run.tlasMs /= std::max(timed, 1U);
    run.asBytes = f.renderer->stats()
                      .memory.categories
                      .at(static_cast<std::size_t>(rhi::MemoryCategory::AccelerationStructures))
                      .used;
    return run;
}

} // namespace

TEST_CASE("G-rotate: Stress-7b spins keep their TLAS and match residency off" *
          doctest::test_suite("stress")) {
    // docs/geometry.md §9: residency depends on distance only, so a camera turning in place
    // keeps every instance's BLAS LOD and TLAS membership, exactly, on every frame. Each spin
    // starts after kWarmup frames at its first pose, which create the wanted BLAS LODs within
    // the per-frame build budget and run out the 30-frame hold. FLIP against residency off
    // (rtLodPixels = 0: LOD0, nothing dropped) is sampled every kFlipEvery frames.
    constexpr double kFlip = 0.02;
    constexpr std::uint32_t kWarmup = 64;
    constexpr std::size_t kFlipEvery = 40;
    const auto dir = stressCook();
    if (!dir) {
        return;
    }
    SceneFixture f(stressDevice(), loadStress);
    const std::vector<renderer::CameraDesc> path = spinPath(*dir);
    // The first build_blas builds every LOD0 BLAS of the load; later ones build BLAS LODs within
    // the per-frame triangle budget.
    bool loadBuild = true;
    renderer::FrameDesc frame = value(f.builder.build(f.world, f.assets, *f.renderer), "build");
    for (std::size_t s = 0; s < kSpins; ++s) {
        CAPTURE(s);
        const auto cameras = std::span(path).subspan(s * kSpinFrames, kSpinFrames);
        frame.rtLodPixels = 2.0F;
        const SpinRun on = runSpin(f, frame, cameras, kWarmup, kFlipEvery);
        frame.rtLodPixels = 0.0F;
        const SpinRun off = runSpin(f, frame, cameras, kWarmup, kFlipEvery);
        double blasMs = 0.0;
        for (const double ms :
             std::span(on.blasMs).subspan(loadBuild && !on.blasMs.empty() ? 1 : 0)) {
            blasMs = std::max(blasMs, ms);
        }
        loadBuild = false;
        std::array<std::size_t, gpu::kBlasLods + 1> tiers{}; // LOD0-3, then dropped
        for (const std::uint8_t lod : on.tiers) {
            ++tiers.at(lod == renderer::kNotInTlas ? gpu::kBlasLods : lod);
        }
        REQUIRE(on.displays.size() == off.displays.size());
        double worst = 0.0;
        for (std::size_t i = 0; i < on.displays.size(); ++i) {
            worst = std::max(
                worst, meanFlip(off.displays[i], on.displays[i], kExtent.width, kExtent.height));
        }
        MESSAGE("spin " << s << ": LOD0-3 " << tiers[0] << " / " << tiers[1] << " / " << tiers[2]
                        << " / " << tiers[3] << ", dropped " << tiers[4] << "; build_tlas "
                        << on.tlasMs << " ms on, " << off.tlasMs << " ms off; longest build_blas "
                        << blasMs << " ms over " << on.blasMs.size() << " builds; AS "
                        << (on.asBytes >> 20U) << " MiB; worst FLIP " << worst);
        CHECK(on.changed == 0);
        CHECK(worst <= kFlip);
    }
}

} // namespace kagami::test
