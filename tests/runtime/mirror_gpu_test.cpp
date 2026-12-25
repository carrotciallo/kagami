// SPDX-License-Identifier: Apache-2.0
// The Mirror component (docs/rendering.md §4.7) on cooked models.
#include "cooker_fixtures.hpp"
#include "renderer_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/frame_builder.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <filesystem>
#include <format>
#include <numbers>
#include <optional>
#include <string_view>

namespace kagami::test {

using runtime::World;

TEST_CASE("a Mirror component throws sunlight, and needs a model with a smooth metal part") {
    const ScratchDir scratch("mirror");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    const auto box = [&](std::string_view name, std::string_view material) {
        const Guid guid = deriveGuid(Guid{}, name);
        const auto path = source / std::format("{}.procmesh.json", name);
        writeText(path, std::format(R"({{"shape": "box", "material": {}}})", material));
        writeText(path.string() + ".meta.json", std::format(R"({{"guid": "{}"}})", toString(guid)));
        return guid;
    };
    const Guid metal =
        box("metal", R"({"metallic": 1, "roughness": 0, "baseColor": [0.9, 0.9, 0.9, 1]})");
    const Guid gray =
        box("gray", R"({"metallic": 0, "roughness": 1, "baseColor": [0.5, 0.5, 0.5, 1]})");
    REQUIRE(cook(source, out).failed == 0);

    const RendererFixture f;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    World world{value(World::create(runtime::Registry{}), "World::create")};
    const auto spawn = [&](std::optional<Guid> model, const runtime::Transform& transform,
                           std::optional<runtime::Mirror> mirror) {
        return value(world.apply(runtime::SpawnEntity{
                         .model = model, .mirror = mirror, .transform = transform}),
                     "spawn")
            .entity;
    };
    // The sun shines past the edge of a ceiling onto a mirror that faces up, and back to the
    // ceiling.
    unwrap(world.apply(runtime::SpawnEntity{
               .light = runtime::Light{.kind = runtime::LightKind::Directional,
                                       .intensity = 1000.0F,
                                       .angularRadius = 0.0F},
               .transform = {.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.4F * kPi)}}),
           "sun");
    spawn(gray, {.position = {3.0, 0.0, 0.0}}, std::nullopt);
    const runtime::Mirror top{
        .center = {0.0F, 0.5F, 0.0F}, .halfU = {0.0F, 0.0F, 0.5F}, .halfV = {0.5F, 0.0F, 0.0F}};
    spawn(metal, {}, top);
    spawn(gray, {.position = {0.0, 3.0, -0.8}, .scale = {4.0F, 0.1F, 0.4F}}, std::nullopt);
    unwrap(world.apply(runtime::SetCamera{
               .camera = {.position = {0.0, 1.5, -0.8},
                          .rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.5F * kPi)}}),
           "camera");
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    const renderer::FrameDesc desc = value(builder.build(world, assets, *f.renderer), "build");
    REQUIRE(desc.mirrors.size() == 1);
    CHECK(desc.mirrors[0].instance == 1);
    constexpr platform::Extent kExtent{64, 64};
    const renderer::FrameReadback view =
        f.render(desc, {.extent = kExtent, .readbacks = renderer::Readback::Radiance}, 32);
    const double lit = view.radiance[((std::size_t{32} * kExtent.width) + 32) * 4];
    const double expected =
        1000.0 * std::sin(0.4 * std::numbers::pi) * 0.9 * 0.5 / std::numbers::pi;
    CHECK(lit == doctest::Approx(expected).epsilon(0.05));

    // Without a model, or with one that is not a mirror.
    for (const std::optional<Guid>& model : {std::optional<Guid>{}, std::optional(gray)}) {
        const runtime::Entity entity = spawn(model, {}, top);
        CHECK_FALSE(builder.build(world, assets, *f.renderer).has_value());
        unwrap(world.apply(runtime::RemoveEntity{.entity = entity}), "remove");
    }
    unwrap(f.device->waitIdle(), "waitIdle");
}

} // namespace kagami::test
