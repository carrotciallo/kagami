// SPDX-License-Identifier: Apache-2.0
// Skins, clips and rigid parts under moving nodes (docs/animation.md §3): the cooked data puts
// every vertex where the glTF file does.

#include "cooker_fixtures.hpp"
#include "ingest_gltf.hpp"
#include "rig_fixture.hpp"
#include "root_motion.hpp"
#include "scratch_dir.hpp"

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/math.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <doctest/doctest.h>
#include <ozz/animation/offline/raw_animation.h>
#include <ozz/animation/offline/raw_animation_utils.h>
#include <ozz/base/maths/transform.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <numbers>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;

constexpr std::uint32_t kNoSkin = runtime::cooked::kNoSkin;

struct CookedRig {
    runtime::CookedModel model;
    std::vector<runtime::CookedMesh> meshes; ///< By part.
    animation::AnimationSet set;
};

/// `meta` holds members of the meta after the GUID.
[[nodiscard]] CookedRig cookRig(const std::filesystem::path& root, const RigGlb& options,
                                std::string_view meta = "") {
    const Guid guid = deriveGuid(Guid{}, "rig-model");
    const std::filesystem::path source = root / "source";
    std::filesystem::create_directories(source);
    REQUIRE(platform::writeFileAtomic(source / "rig.glb", rigGlb(options)).has_value());
    writeText(source / "rig.glb.meta.json",
              std::format(R"({{"guid": "{}"{}}})", toString(guid), meta));
    REQUIRE(cook(source, root / "out").failed == 0);
    runtime::CookedModel model = cookedModel(root / "out", guid);
    REQUIRE_FALSE(model.animation.isNull());
    std::vector<runtime::CookedMesh> meshes;
    for (const runtime::cooked::Part& part : model.parts) {
        auto mesh = runtime::readCookedMesh(artifactOf(root / "out", part.mesh));
        REQUIRE(mesh.has_value());
        meshes.push_back(std::move(*mesh));
    }
    auto set = animation::AnimationSet::load(artifactOf(root / "out", model.animation));
    REQUIRE(set.has_value());
    return {.model = std::move(model), .meshes = std::move(meshes), .set = std::move(*set)};
}

/// The vertices of a part under `pose`, sorted: cooking reorders them.
[[nodiscard]] std::vector<Vec3> posed(const CookedRig& rig, std::size_t part,
                                      const animation::Pose& pose) {
    const std::uint32_t skin = rig.model.parts[part].skin;
    std::vector<gpu::Float3x4> palette(rig.set.skins()[skin].joints.size());
    rig.set.skinMatrices(skin, pose, palette);
    const runtime::CookedMesh& mesh = rig.meshes[part];
    std::vector<Vec3> out;
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const gpu::Float3& p = mesh.vertices[i].position;
        const gpu::SkinInfluence& v = mesh.influences[i];
        Vec3 sum{};
        for (const auto& [joints, weights] :
             {std::pair(v.joints.x, v.weights.x), std::pair(v.joints.y, v.weights.y)}) {
            for (const std::uint32_t shift : {0U, 16U}) {
                const auto& rows = palette[(joints >> shift) & 0xffffU].rows;
                const auto along = [&p](const gpu::Float4& r) {
                    return (r.x * p.x) + (r.y * p.y) + (r.z * p.z) + r.w;
                };
                sum = sum + (Vec3{along(rows[0]), along(rows[1]), along(rows[2])} *
                             (static_cast<float>((weights >> shift) & 0xffffU) / 65535.0F));
            }
        }
        out.push_back(sum);
    }
    std::ranges::sort(out, {}, [](const Vec3& v) {
        return std::pair(std::round(v.y * 100.0F), std::round(v.x * 100.0F));
    });
    return out;
}

void checkNear(const Vec3& a, const Vec3& b) {
    CAPTURE(a.x);
    CAPTURE(a.y);
    CAPTURE(a.z);
    CHECK(length(a - b) < 2e-3F);
}

/// Where the tip carries the point `p` of its own space when turned by `angle` about z.
[[nodiscard]] Vec3 onTip(const Vec3& p, float angle) {
    const float c = std::cos(angle);
    const float s = std::sin(angle);
    const Vec3 local{(c * p.x) - (s * p.y), (s * p.x) + (c * p.y) + 1.0F, p.z}; // root space
    return Vec3{local.x * 0.5F, (local.y * 0.5F) + 1.0F, local.z * 0.5F};
}

} // namespace

TEST_CASE("cooked skins and clips pose every vertex as glTF does") {
    const ScratchDir root("cooker-rig");
    const CookedRig rig = cookRig(root.path(), {});
    REQUIRE(rig.model.parts.size() == 3); // body, prop, still: the order of the nodes.
    CHECK(rig.model.parts[0].skin == 0);
    CHECK(rig.model.parts[1].skin == 1);
    CHECK(rig.model.parts[2].skin == kNoSkin);
    CHECK(rig.meshes[2].influences.empty());
    CHECK(rig.meshes[0].coarseVertexCount == rig.meshes[0].vertices.size());
    CHECK(rig.meshes[0].blasLods.empty());
    CHECK_FALSE(rig.meshes[0].streamable());
    CHECK(rig.set.jointCount() == 3); // armature, root, tip; the prop is carried by the tip.
    REQUIRE(rig.set.clipCount() == 1);
    CHECK(rig.set.clipName(0) == "bend");
    CHECK(rig.set.clipDuration(0) == 2.0F);

    // At rest: the body ignores its node's translation, and the prop is where the file puts it.
    animation::Pose pose;
    rig.set.rest(pose);
    std::vector<Vec3> body = posed(rig, 0, pose);
    REQUIRE(body.size() == 4);
    checkNear(body[0], {0.0F, 1.0F, 0.0F});
    checkNear(body[3], {0.5F, 2.0F, 0.0F});
    checkNear(posed(rig, 1, pose)[0], onTip({0.0F, 0.5F, 0.0F}, 0.0F));
    // The model's bounds hold for the rest pose: the prop reaches y 2.75, the still mesh z 3.
    CHECK(rig.model.boundsMin.y == doctest::Approx(0.0F));
    CHECK(rig.model.boundsMax.x == doctest::Approx(1.0F));
    CHECK(rig.model.boundsMax.y == doctest::Approx(2.75F));
    CHECK(rig.model.boundsMax.z == doctest::Approx(3.0F));

    // glTF turns at a constant speed between keys.
    for (const float t : {0.0F, 1.0F / 3.0F, 0.5F, 1.0F, 1.25F}) {
        CAPTURE(t);
        const float angle = std::numbers::pi_v<float> / 2.0F * (t <= 1.0F ? t : 2.0F - t);
        rig.set.evaluate(0, t, false, pose);
        body = posed(rig, 0, pose);
        const auto has = [&body](const Vec3& p) {
            return std::ranges::any_of(body, [&p](const Vec3& v) { return length(v - p) < 2e-3F; });
        };
        CHECK(has({0.0F, 1.0F, 0.0F}));               // on the root
        CHECK(has(onTip({0.0F, 1.0F, 0.0F}, angle))); // on the tip
        const Vec3 half = (onTip({1.0F, 1.0F, 0.0F}, angle) + Vec3{0.5F, 2.0F, 0.0F}) * 0.5F;
        CHECK(has(half)); // half on each
        const std::vector<Vec3> prop = posed(rig, 1, pose);
        CHECK(std::ranges::any_of(prop, [&](const Vec3& v) {
            return length(v - onTip({1.0F, 2.5F, 0.0F}, angle)) < 2e-3F;
        }));
    }
}

TEST_CASE("step and cubic spline keys keep their shape") {
    const auto tipAngle = [](std::string_view interpolation, double seconds) {
        const ScratchDir root("cooker-rig-keys");
        const CookedRig rig = cookRig(root.path(), {.interpolation = interpolation});
        animation::Pose pose;
        rig.set.evaluate(0, seconds, false, pose);
        const auto& rows = pose.joints()[2].rows;
        return std::atan2(rows[1].x, rows[0].x) * 180.0F / std::numbers::pi_v<float>;
    };
    CHECK(std::abs(tipAngle("STEP", 0.99)) < 0.1F);
    CHECK(std::abs(tipAngle("STEP", 1.01) - 90.0F) < 0.1F);
    // Zero tangents: s = 0.25 blends the quaternions by 0.15625.
    const float s = 0.15625F;
    const float z = s * std::numbers::sqrt2_v<float> / 2.0F;
    const float expected =
        2.0F * std::atan2(z, (1.0F - s) + z) * 180.0F / std::numbers::pi_v<float>;
    CHECK(std::abs(tipAngle("CUBICSPLINE", 0.25) - expected) < 0.1F);
}

TEST_CASE("a model without an animated part, or with animation off, stays rigid") {
    const Guid guid = deriveGuid(Guid{}, "rig-model");
    const auto off = cooker::ingestGltf(rigGlb(), guid, {.animation = false});
    REQUIRE(off.has_value());
    CHECK(off->animation.skeleton.empty());
    CHECK(std::ranges::all_of(off->parts, [](const cooker::IngestedPart& part) {
        return part.skin == kNoSkin && part.influences.empty();
    }));
    // The body is then an ordinary mesh at its node.
    CHECK(off->parts[0].vertices[0].position.x == doctest::Approx(100.0F));

    const auto plain = cooker::ingestGltf(triangleGlb(), guid);
    REQUIRE(plain.has_value());
    CHECK(plain->animation.skeleton.empty());
}

TEST_CASE("the head joint gets a skin of its own in the bind pose of the mesh") {
    const Guid guid = deriveGuid(Guid{}, "rig-model");
    const auto none = cooker::ingestGltf(rigGlb(), guid);
    REQUIRE(none.has_value());
    CHECK(none->headSkin == kNoSkin);
    CHECK(none->animation.skins.size() == 2);

    const auto model = cooker::ingestGltf(rigGlb(), guid, {.head = "tip"});
    REQUIRE(model.has_value());
    REQUIRE(model->headSkin == 2); // After those of the body and the prop.
    const animation::Skin& head = model->animation.skins.at(2);
    CHECK(head.joints == std::vector<std::uint16_t>{2});
    REQUIRE(head.inverseBind.size() == 1);
    // The body binds the tip at y 1; at rest it is scaled and higher up.
    CHECK(head.inverseBind[0].rows[1].y == 1.0F);
    CHECK(head.inverseBind[0].rows[1].w == -1.0F);

    const auto unknown = cooker::ingestGltf(rigGlb(), guid, {.head = "nobody"});
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().message.contains("exactly one joint"));
    const auto rigid = cooker::ingestGltf(rigGlb(), guid, {.animation = false, .head = "tip"});
    REQUIRE_FALSE(rigid.has_value());
    CHECK(rigid.error().message.contains("no animated part"));
}

TEST_CASE("unsupported and damaged rigs fail with their reason") {
    const Guid guid = deriveGuid(Guid{}, "rig-model");
    const auto fails = [&guid](const RigGlb& options, std::string_view reason) {
        const auto ingested = cooker::ingestGltf(rigGlb(options), guid);
        REQUIRE_FALSE(ingested.has_value());
        CAPTURE(ingested.error().message);
        CHECK(ingested.error().message.contains(reason));
    };
    fails({.morph = true}, "morph targets");
    fails({.attributes = R"(,"JOINTS_1":3,"WEIGHTS_1":2)"}, "more than four influences");
    fails({.weights = {0, 0, 0, 0}}, "no valid weights");
    fails({.weights = {0.5F, 0.5F, -1, 0}}, "no valid weights");
    fails({.clipName = "a clip whose name does not fit into the sixty-three bytes of a string64"},
          "longer than 63 bytes");
    const auto unnamed = cooker::ingestGltf(rigGlb({.clipName = ""}), guid);
    REQUIRE(unnamed.has_value());
    CHECK(unnamed->animation.clips.at(0).name == "clip/0");
}

TEST_CASE("events and root motion come from the meta") {
    const ScratchDir root("cooker-rig-walk");
    const CookedRig rig = cookRig(root.path(), {.walk = true},
                                  R"(, "clips": {"bend": {"rootMotion": "root", "events": [
            {"time": 1.5, "name": "right"}, {"time": 0.5, "name": "left"}]}})");
    std::vector<std::string_view> events;
    rig.set.passedEvents(0, 0.0, 2.0, false, events);
    CHECK(events == std::vector<std::string_view>{"left", "right"});
    REQUIRE(rig.set.hasRootMotion(0));
    // The armature above the root halves its 4 m.
    CHECK(rig.set.rootMotion(0, 0.0, 2.0, false).x == doctest::Approx(2.0));
    CHECK(rig.set.rootMotion(0, 0.0, 0.5, false).x == doctest::Approx(0.5));
    animation::Pose pose;
    for (const double t : {0.0, 0.7, 2.0}) {
        rig.set.evaluate(0, t, false, pose);
        CHECK(std::abs(pose.joints()[1].rows[0].w) < 1e-3F); // The root stays.
    }

    const auto fails = [](const RigGlb& glb, std::string_view meta) {
        const ScratchDir directory("cooker-rig-bad");
        const std::filesystem::path source = directory.path() / "source";
        std::filesystem::create_directories(source);
        REQUIRE(platform::writeFileAtomic(source / "rig.glb", rigGlb(glb)).has_value());
        writeText(source / "rig.glb.meta.json",
                  std::format(R"({{"guid": "{}", "clips": {}}})",
                              toString(deriveGuid(Guid{}, "rig-model")), meta));
        return cook(source, directory.path() / "out").failed == 1;
    };
    CHECK(fails({}, R"({"run": {}})"));
    CHECK(fails({}, R"({"bend": {"event": []}})"));
    CHECK(fails({}, R"({"bend": {"events": [{"time": 1}]}})"));
    CHECK(fails({}, R"({"bend": {"events": [{"time": 2.5, "name": "late"}]}})"));
    CHECK(fails({}, R"({"bend": {"rootMotion": "hips"}})"));
    CHECK(fails({.walk = true}, R"({"bend": {"rootMotion": "tip"}})")); // The root moves above it.
}

TEST_CASE("the meta of a model names its limbs") {
    const ScratchDir root("cooker-ik");
    const Guid guid = deriveGuid(Guid{}, "legs-model");
    int run = 0;
    const auto cookLegs = [&](std::string_view meta) {
        const std::filesystem::path directory = root.path() / std::to_string(run++);
        std::filesystem::create_directories(directory / "source");
        REQUIRE(platform::writeFileAtomic(directory / "source/legs.glb", legsGlb()).has_value());
        writeText(directory / "source/legs.glb.meta.json",
                  std::format(R"({{"guid": "{}"{}}})", toString(guid), meta));
        return cook(directory / "source", directory / "out").failed == 0 ? directory / "out"
                                                                         : std::filesystem::path{};
    };
    const std::filesystem::path out = cookLegs(kLegs);
    REQUIRE_FALSE(out.empty());
    const Guid clips = cookedModel(out, guid).animation;
    const auto set = animation::AnimationSet::load(artifactOf(out, clips));
    REQUIRE(set.has_value());
    const animation::IkRig& rig = set->ik();
    REQUIRE(rig.chains.size() == 2);
    animation::Pose pose;
    set->rest(pose);
    checkNear(animation::originOf(pose.joints()[rig.hips]), {0.0F, 1.0F, 0.0F});
    CHECK(rig.chains[0].name == "left");
    CHECK(rig.chains[0].pole == Vec3{0.0F, 0.0F, -1.0F});
    CHECK(rig.chains[0].foot == 0.08F);
    checkNear(animation::originOf(pose.joints()[rig.chains[0].joints[1]]), {-0.12F, 0.52F, -0.05F});
    checkNear(animation::originOf(pose.joints()[rig.chains[1].joints[2]]), {0.12F, 0.08F, 0.0F});

    for (const std::string_view chain :
         {R"("a": {"joints": ["thighL", "shinL"], "pole": [0, 0, 1]})",
          R"("a": {"joints": ["thighL", "shinL", "toe"], "pole": [0, 0, 1]})",
          R"("a": {"joints": ["shinL", "thighL", "footL"], "pole": [0, 0, 1]})",
          R"("a": {"joints": ["thighL", "shinL", "footR"], "pole": [0, 0, 1]})",
          R"("a": {"joints": ["thighL", "shinL", "footL"], "pole": [0, 0, 0]})",
          R"("a": {"joints": ["thighL", "shinL", "footL"]})",
          R"("a": {"joints": ["thighL", "shinL", "footL"], "pole": [0, 0, 1], "foot": 0.1})",
          R"("a": {"joints": ["thighL", "shinL", "footL"], "pole": [0, 0, 1], "feet": 0.1})", ""}) {
        CAPTURE(chain);
        CHECK(cookLegs(std::format(R"(, "ik": {{"chains": {{{}}}}})", chain)).empty());
    }
    CHECK(cookLegs(std::string(kLegs) + R"(, "animation": false)").empty());
}

TEST_CASE("a clip without its root motion is the same clip when the motion comes back") {
    using ozz::animation::offline::RawAnimation;
    // Above the root as exporters of Z-up tools leave it: lying down and in centimeters.
    const Quat lying = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -std::numbers::pi_v<float> / 2.0F);
    RawAnimation::JointTrack armature;
    armature.translations.push_back({0.0F, {0.5F, 0.0F, 0.25F}});
    armature.rotations.push_back({0.0F, {lying.x, lying.y, lying.z, lying.w}});
    armature.scales.push_back({0.0F, {0.01F, 0.01F, 0.01F}});
    RawAnimation::JointTrack hips;
    constexpr float kDuration = 1.37F;
    for (int i = 0; i <= 8; ++i) {
        const float t = kDuration * static_cast<float>(i) / 8.0F;
        const Quat turn = quatFromAxisAngle({0.0F, 0.0F, 1.0F}, 4.0F * t); // 5.5 rad, z is up.
        const Quat q = turn * quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.3F * std::sin(5.0F * t));
        hips.translations.push_back({t, {100.0F * t, 20.0F * t * t, 90.0F + (5.0F * t)}});
        hips.rotations.push_back({t, {q.x, q.y, q.z, q.w}});
    }
    hips.scales.push_back({0.0F, {1.0F, 1.0F, 1.0F}});
    const auto model = [&](const RawAnimation::JointTrack& track, float t) {
        ozz::math::Transform local{};
        REQUIRE(ozz::animation::offline::SampleTrack(track, t, &local));
        const Vec3 p =
            rotate(lying, Vec3{local.translation.x, local.translation.y, local.translation.z}) *
            0.01F;
        return std::pair(
            p + Vec3{0.5F, 0.0F, 0.25F},
            lying * Quat{local.rotation.x, local.rotation.y, local.rotation.z, local.rotation.w});
    };
    RawAnimation::JointTrack still = hips;
    const std::array tracks{&armature, &still};
    const auto root = cooker::extractRootMotion(tracks, kDuration);
    REQUIRE(root.has_value());
    REQUIRE(root->size() == 84); // 82.2 steps of 1/60 s.
    CHECK(root->back().yaw == doctest::Approx(4.0 * 1.37).epsilon(1e-3));
    for (std::size_t i = 0; i < root->size(); i += 7) {
        const float t = kDuration * static_cast<float>(i) / static_cast<float>(root->size() - 1);
        const auto [p, q] = model(hips, t);
        const auto [p0, q0] = model(still, t);
        const animation::GroundMotion& motion = (*root)[i];
        const Quat yaw = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, static_cast<float>(motion.yaw));
        checkNear(rotate(yaw, p0) +
                      Vec3{static_cast<float>(motion.x), 0.0F, static_cast<float>(motion.z)},
                  p);
        const Vec3 axis{0.3F, 0.5F, 0.8F};
        checkNear(rotate(yaw * q0, axis), rotate(q, axis));
        checkNear({p0.x, 0.0F, p0.z}, {0.5F, 0.0F, 0.25F}); // Over the start.
    }
}
