// SPDX-License-Identifier: Apache-2.0
// The scenes that a project or the user starts with. What stands in them are boxes that the project
// gets as assets of its own, so that there is something to see, to move and to give a material.
#include "asset_browser.hpp"
#include "project.hpp"

#include <kagami/runtime/components.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::editor {
namespace {

/// A box with the edge 1 m.
struct Block {
    std::string_view name;
    std::string_view color; ///< Linear Rec.709.
};
constexpr std::array kBlocks{Block{"light", "0.58, 0.57, 0.54"}, Block{"warm", "0.55, 0.35, 0.19"},
                             Block{"dark", "0.12, 0.13, 0.16"}};

struct Solid {
    std::string_view name;
    std::string_view block;
    std::array<float, 3> center;
    std::array<float, 3> size;
};
/// A start without its blocks.
struct Start {
    std::string_view resources; ///< The members of the object.
    std::string_view lights;    ///< Entities, each with a comma behind it. Their ids are from 101.
    std::span<const Solid> solids;
};

constexpr std::array kRoom{
    Solid{"Floor", "light", {0.0F, -0.1F, 0.0F}, {8.0F, 0.2F, 8.0F}},
    Solid{"Ceiling", "light", {0.0F, 3.3F, 0.0F}, {8.0F, 0.2F, 8.0F}},
    Solid{"Back wall", "light", {0.0F, 1.6F, -4.1F}, {8.4F, 3.6F, 0.2F}},
    Solid{"Left wall", "warm", {-4.1F, 1.6F, 0.0F}, {0.2F, 3.6F, 8.0F}},
    Solid{"Right wall", "dark", {4.1F, 1.6F, 0.0F}, {0.2F, 3.6F, 8.0F}},
    Solid{"Table", "warm", {0.0F, 0.4F, -1.0F}, {2.0F, 0.8F, 1.0F}},
};
constexpr std::array kDiorama{
    Solid{"Ground", "light", {0.0F, -0.5F, 0.0F}, {12.0F, 1.0F, 12.0F}},
    Solid{"Terrace", "warm", {0.0F, 0.5F, -4.0F}, {12.0F, 1.0F, 4.0F}},
    Solid{"Step", "dark", {2.0F, 0.25F, -1.5F}, {2.0F, 0.5F, 1.0F}},
    Solid{"Pedestal", "dark", {-1.0F, 0.5F, 1.0F}, {1.2F, 1.0F, 1.2F}},
    Solid{"Crate", "warm", {-1.0F, 1.3F, 1.0F}, {0.6F, 0.6F, 0.6F}},
};

constexpr std::string_view kSun = R"(    {
      "id": 101,
      "components": {
        "Name": {"value": "Sun"},
        "Transform": {"position": [0, 6, 0], "rotation": [-0.372361, 0.371505, 0.165835, 0.834164]},
        "Light": {"kind": "Sun", "intensity": 100000.0, "angularRadius": 0.004654}
      }
    },
)";

[[nodiscard]] Start startOf(ProjectTemplate tpl) {
    switch (tpl) {
    case ProjectTemplate::Empty:
        return {.resources = R"("Camera": {"position": [0, 1.8, 5], "ev100": 14},
    "Environment": {"mode": "Atmosphere"})",
                .lights = kSun,
                .solids = {}};
    case ProjectTemplate::LitRoom:
        return {.resources = R"("Camera": {"position": [0, 1.7, 6.5], "ev100": 7.5})",
                .lights = R"(    {
      "id": 101,
      "components": {
        "Name": {"value": "Ceiling light"},
        "Transform": {"position": [0, 3.15, -0.5], "rotation": [-0.7071068, 0, 0, 0.7071068]},
        "Light": {"kind": "Rect", "intensity": 5000.0, "size": [1.6, 1.6]}
      }
    },
)",
                .solids = kRoom};
    case ProjectTemplate::DioramaStarter:
        return {.resources =
                    R"("Camera": {
      "position": [9, 13, 18],
      "rotation": [-0.275289, 0.22037, 0.064987, 0.933504],
      "verticalFov": 0.45,
      "ev100": 13.5
    },
    "Environment": {"mode": "Atmosphere"})",
                .lights = kSun,
                .solids = kDiorama};
    }
    std::unreachable();
}

/// The GUIDs of the blocks in `solids`. Those that the project does not have yet are made.
[[nodiscard]] Result<std::map<std::string_view, Guid>> blocksFor(const std::filesystem::path& root,
                                                                 std::span<const Solid> solids) {
    std::map<std::string_view, Guid> guids;
    const std::vector<SourceAsset> sources =
        solids.empty() ? std::vector<SourceAsset>{} : scanSourceAssets(root);
    for (const Block& block : kBlocks) {
        if (std::ranges::find(solids, block.name, &Solid::block) == solids.end()) {
            continue;
        }
        const std::string path = std::format("blocks/{}.procmesh.json", block.name);
        const auto known = std::ranges::find(sources, path, &SourceAsset::relativePath);
        if (known != sources.end() && !known->guid.isNull()) {
            guids.emplace(block.name, known->guid);
            continue;
        }
        const auto made = createSource(
            root, path,
            std::format("{{\"shape\": \"box\", \"material\": {{\"metallic\": 0, \"baseColor\": "
                        "[{}, 1], \"roughness\": 0.8}}}}\n",
                        block.color));
        if (!made) {
            return std::unexpected(made.error());
        }
        guids.emplace(block.name, made->guid);
    }
    return guids;
}

} // namespace

Result<SourceAsset> createScene(const std::filesystem::path& root, std::string_view name,
                                ProjectTemplate tpl) {
    const Start start = startOf(tpl);
    const auto blocks = blocksFor(root, start.solids);
    if (!blocks) {
        return std::unexpected(blocks.error());
    }
    std::string entities(start.lights);
    std::uint32_t id = 0;
    for (const Solid& solid : start.solids) {
        const auto& [x, y, z] = solid.center;
        const auto& [width, height, depth] = solid.size;
        entities += std::format(
            R"(    {{
      "id": {},
      "components": {{
        "Name": {{"value": "{}"}},
        "Transform": {{"position": [{}, {}, {}], "scale": [{}, {}, {}]}},
        "Model": {{"asset": "{}"}},
        "RigidBody": {{"motion": "Static", "halfExtents": [{}, {}, {}]}}
      }}
    }},
)",
            ++id, solid.name, x, y, z, width, height, depth, toString(blocks->at(solid.block)),
            width / 2, height / 2, depth / 2);
    }
    entities.resize(entities.rfind(',')); // Behind the last one.
    return createSource(root, std::string(name) + ".scene.json",
                        std::format(R"({{
  "schema_version": {},
  "resources": {{
    {}
  }},
  "entities": [
{}
  ]
}}
)",
                                    runtime::kSchemaVersion, start.resources, entities));
}

} // namespace kagami::editor
