// SPDX-License-Identifier: Apache-2.0
#include "stress7b.hpp"

#include "cook_mesh.hpp"
#include "terrain_mesh.hpp"

#include <kagami/core/json.hpp>
#include <kagami/core/log.hpp>
#include <kagami/core/random.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <numbers>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::cooked::AssetType;
constexpr float kTau = 2.0F * std::numbers::pi_v<float>;
constexpr std::uint32_t kMeshCount = 40;
constexpr std::uint32_t kLampMesh = 10;

struct Scale {
    std::uint32_t rockDepth;
    std::uint32_t grid;
    std::uint32_t textureSize;
    std::uint32_t variants;
    std::uint32_t instances;
    std::uint32_t emissive;
    std::uint32_t minTriangles;
};
constexpr Scale kFull{7, 384, 2048, 5, 20000, 400, 10000000};
constexpr Scale kSmall{3, 40, 32, 1, 200, 4, 100000};

std::span<const std::byte> bytesOf(std::string_view text) {
    return std::as_bytes(std::span(text));
}

struct Output {
    const CookOptions* options = nullptr;
    CookStats* stats = nullptr;
    CookRecord record;

    Result<void> add(Guid guid, AssetType type, std::string_view ext, std::string_view name,
                     std::span<const std::byte> bytes, std::vector<Guid> dependencies = {}) {
        const Hash128 hash = hash128(bytes);
        const std::string path = std::format("data/{}.{}", toHex(hash), ext);
        runtime::cooked::ManifestEntry entry{
            .guid = guid, .type = type, .contentHash = {hash.high, hash.low}, .size = bytes.size()};
        std::ranges::copy(path, entry.path.begin());
        std::ranges::copy(name, entry.name.begin());
        if (auto result = platform::writeFileAtomic(options->outDir / path, bytes); !result) {
            return result;
        }
        ++stats->written;
        record.entries.push_back(entry);
        record.dependencies.push_back(std::move(dependencies));
        return {};
    }
};

std::string vec(Vec3 value) {
    return std::format("[{},{},{}]", value.x, value.y, value.z);
}

std::string yaw(float angle) {
    return std::format("[0,{},0,{}]", std::sin(angle / 2), std::cos(angle / 2));
}

std::string camera(Vec3 position, float angle) {
    return std::format(R"({{"position":{},"rotation":{},"verticalFov":0.95,"ev100":10}})",
                       vec(position), yaw(angle));
}

std::string paths() {
    std::string result = R"({"walk":[)";
    for (std::uint32_t frame = 0; frame < 2000; ++frame) {
        const float angle = kTau * static_cast<float>(frame) / 2000.0F;
        if (frame != 0) {
            result += ',';
        }
        result += camera({120 * std::sin(angle), 2.0F, 120 * std::cos(angle)}, angle - (kTau / 4));
    }
    result += R"(],"spin":[)";
    for (std::uint32_t view = 0; view < 3; ++view) {
        result += view == 0 ? "[" : ",[";
        for (std::uint32_t frame = 0; frame < 240; ++frame) {
            if (frame != 0) {
                result += ',';
            }
            result += camera({(static_cast<float>(view) * 45.0F) - 45.0F, 3.0F, 30.0F},
                             kTau * static_cast<float>(frame) / 240.0F);
        }
        result += ']';
    }
    result += R"(],"teleport":[)";
    for (std::uint32_t cut = 0; cut < 8; ++cut) {
        const float angle = kTau * static_cast<float>(cut) / 8.0F;
        if (cut != 0) {
            result += ',';
        }
        result += camera({165 * std::sin(angle), 4.0F, 165 * std::cos(angle)}, angle);
    }
    result += "]}\n";
    return result;
}

std::string scene(const Scale& scale, std::uint32_t seed, std::span<const Guid> models) {
    std::string result = std::format(
        R"({{"schema_version":{},"resources":{{"Camera":{},"Environment":{{"mode":"Uniform","radiance":[1450,1650,2050]}}}},"entities":[)",
        runtime::kSchemaVersion, camera({0, 3, 35}, 0));
    Pcg32 scatter(seed, 0);
    for (std::uint32_t i = 0; i < scale.instances; ++i) {
        Vec3 position;
        Vec3 stretch{1, 1, 1};
        std::string rotation = "[0,0,0,1]";
        std::uint32_t model = 0;
        if (i < 16) {
            // Sixteen 100 m tiles with shared flat margins.
            const auto row = i / 4;
            position = {(static_cast<float>(i % 4) * 100.0F) - 150, 0,
                        (static_cast<float>(row) * 100.0F) - 150};
            model = 30 + (i % 10);
        } else if (i < 20) {
            constexpr std::array<Vec3, 4> kWallPositions{Vec3{0, 5, -200}, Vec3{0, 5, 200},
                                                         Vec3{-200, 5, 0}, Vec3{200, 5, 0}};
            constexpr std::array<std::string_view, 4> kWallRotations{
                "[0.707106781,0,0,0.707106781]", "[0.707106781,0,0,0.707106781]",
                "[0.5,0.5,-0.5,0.5]", "[0.5,0.5,-0.5,0.5]"};
            position = kWallPositions[i - 16];
            stretch = {4, 1, 0.10F};
            rotation = kWallRotations[i - 16];
            model = 34 + i - 16;
        } else {
            const auto scatterIndex = i - 20;
            const bool emits = scatterIndex < scale.emissive;
            // Cycle every material variant and mesh. Terrain variants become small stone slabs.
            model = (scatterIndex % (scale.variants * kMeshCount));
            if (emits) {
                model = kLampMesh;
            }
            position = {(scatter.nextFloat01() - 0.5F) * 385, emits ? 1.35F : 0.02F,
                        (scatter.nextFloat01() - 0.5F) * 385};
            const float size = 0.6F + (0.7F * scatter.nextFloat01());
            stretch =
                model % kMeshCount >= 30 ? Vec3{0.026F, 0.5F, 0.026F} : Vec3{size, size, size};
            if (emits) {
                stretch = {0.25F, 0.34F, 0.25F};
            }
            rotation = yaw(kTau * scatter.nextFloat01());
            if (emits) {
                model = scale.variants * kMeshCount;
            }
        }
        if (i != 0) {
            result += ',';
        }
        std::format_to(
            std::back_inserter(result),
            R"({{"id":{},"components":{{"Transform":{{"position":{},"rotation":{},"scale":{}}},"Model":{{"asset":"{}"}}}}}})",
            i + 1, vec(position), rotation, vec(stretch), toString(models[model]));
    }
    result += "]}";
    return result;
}

Result<void> materialTextures(Output& out, runtime::cooked::Material& material, Guid model,
                              std::uint32_t size, std::uint32_t seed, std::string_view name) {
    struct PixelNoise {
        std::uint8_t base;
        std::uint8_t roughness;
        std::uint8_t metal;
    };
    // Bilinear interpolation over a periodic coarse lattice keeps the surface coherent at 2048².
    constexpr std::uint32_t kPeriod = 16;
    Pcg32 noise(seed, 1);
    std::array<PixelNoise, kPeriod * kPeriod> grid{};
    for (auto& pixel : grid) {
        pixel = {.base = static_cast<std::uint8_t>(noise.nextBounded(120) + 60),
                 .roughness = static_cast<std::uint8_t>(noise.nextBounded(130) + 110),
                 .metal = static_cast<std::uint8_t>(noise.nextBounded(50))};
    }
    const auto sample = [&](std::uint32_t x, std::uint32_t y, auto channel) {
        const auto cell = size / kPeriod;
        const auto lerp = [cell](int a, int b, std::uint32_t t) {
            const int weight = static_cast<int>(t);
            return a + ((b - a) * weight / static_cast<int>(cell));
        };
        const auto at = [&](std::uint32_t col, std::uint32_t row) {
            return grid[((row % kPeriod) * kPeriod) + (col % kPeriod)].*channel;
        };
        const auto u = x / cell;
        const auto v = y / cell;
        return lerp(lerp(at(u, v), at(u + 1, v), x % cell),
                    lerp(at(u, v + 1), at(u + 1, v + 1), x % cell), y % cell);
    };

    std::vector<std::uint8_t> rgba(std::size_t{size} * size * 4, 255);
    constexpr std::array kSlots{&runtime::cooked::Material::baseColor,
                                &runtime::cooked::Material::normal,
                                &runtime::cooked::Material::metalRough};
    constexpr std::array<std::string_view, 3> kMaps{"base_color", "normal", "orm"};
    for (std::size_t map = 0; map < kSlots.size(); ++map) {
        for (std::uint32_t y = 0; y < size; ++y) {
            for (std::uint32_t x = 0; x < size; ++x) {
                const auto offset = ((std::size_t{y} * size) + x) * 4;
                const int height = sample(x, y, &PixelNoise::base);
                if (map == 0) {
                    rgba[offset] = static_cast<std::uint8_t>(height + 20);
                    rgba[offset + 1] = static_cast<std::uint8_t>(height + 8);
                    rgba[offset + 2] = static_cast<std::uint8_t>(height);
                } else if (map == 1) {
                    const auto dx = static_cast<float>(
                        height - sample(x + (size / 128) + 1, y, &PixelNoise::base));
                    const auto dy = static_cast<float>(
                        height - sample(x, y + (size / 128) + 1, &PixelNoise::base));
                    const auto n = normalize(Vec3{dx, dy, 45.0F});
                    rgba[offset] = static_cast<std::uint8_t>(127.5F * (n.x + 1));
                    rgba[offset + 1] = static_cast<std::uint8_t>(127.5F * (n.y + 1));
                    rgba[offset + 2] = static_cast<std::uint8_t>(127.5F * (n.z + 1));
                } else {
                    rgba[offset] = static_cast<std::uint8_t>(160 + (height / 2));
                    rgba[offset + 1] =
                        static_cast<std::uint8_t>(sample(x, y, &PixelNoise::roughness));
                    rgba[offset + 2] = static_cast<std::uint8_t>(sample(x, y, &PixelNoise::metal));
                }
            }
        }
        const Guid guid = deriveGuid(model, kMaps[map]);
        material.*kSlots[map] = guid;
        const auto image = encodeRgba8(
            size, size, rgba, map == 0 ? TextureRole::Color : TextureRole::Data, out.options->jobs);
        if (auto added = out.add(guid, AssetType::Texture, "ktx2",
                                 std::format("{}/{}", name, kMaps[map]), runtime::writeKtx2(image));
            !added) {
            return added;
        }
    }
    return {};
}

Result<void> cookVariants(Output& out, const Scale& scale, Guid sceneId, std::uint32_t seed,
                          std::uint32_t meshIndex, TerrainShape shape, Guid meshId,
                          const runtime::CookedMesh& mesh, std::span<Guid> models) {
    Pcg32 materialSeeds(seed, 3 + meshIndex);
    for (std::uint32_t variant = 0; variant < scale.variants; ++variant) {
        const auto modelName = std::format("stress7b/model/{}/{}", meshIndex, variant);
        const auto id = deriveGuid(sceneId, modelName);
        models[(variant * kMeshCount) + meshIndex] = id;
        runtime::cooked::Material material{};
        material.doubleSided = shape == TerrainShape::Terrain ? 1U : 0U;
        if (auto added = materialTextures(out, material, id, scale.textureSize,
                                          materialSeeds.nextU32(), modelName);
            !added) {
            return added;
        }
        const runtime::CookedModel model{.boundsMin = mesh.boundsMin,
                                         .boundsMax = mesh.boundsMax,
                                         .materials = {material},
                                         .parts = {{.mesh = meshId, .material = 0}},
                                         .toon = {}};
        const std::vector deps{meshId, material.baseColor, material.normal, material.metalRough};
        if (auto added = out.add(id, AssetType::Model, "kmodel", modelName,
                                 runtime::writeCookedModel(model), deps);
            !added) {
            return added;
        }
        if (variant == 0 && meshIndex == kLampMesh) {
            constexpr std::string_view kName = "stress7b/lamp";
            const auto lampId = deriveGuid(sceneId, kName);
            models.back() = lampId;
            auto lamp = model;
            lamp.materials[0].emissive = {1200, 560, 170};
            if (auto added = out.add(lampId, AssetType::Model, "kmodel", kName,
                                     runtime::writeCookedModel(lamp), deps);
                !added) {
                return added;
            }
        }
    }
    return {};
}

Result<std::uint64_t> cookModels(Output& out, const Scale& scale, Guid sceneId, std::uint32_t seed,
                                 std::span<Guid> models) {
    Pcg32 geometry(seed, 2);
    std::uint64_t triangles = 0;
    constexpr std::array kShapes{TerrainShape::Rock, TerrainShape::Column, TerrainShape::Arch,
                                 TerrainShape::Terrain};
    for (std::uint32_t i = 0; i < kMeshCount; ++i) {
        const auto shape = kShapes[i / 10];
        const auto name = std::format("stress7b/mesh/{}", i);
        const auto meshId = deriveGuid(sceneId, name);
        // Lamps use the lower end of the dense mesh range to limit the emitter table.
        const auto grid = i == kLampMesh ? std::min(scale.grid, 274U) : scale.grid;
        auto input = makeTerrainMesh(shape, shape == TerrainShape::Rock ? scale.rockDepth : grid,
                                     geometry.nextU32());
        triangles += input.indices.size() / 3;
        auto cooked = cookMesh(std::move(input.vertices), std::move(input.indices),
                               i == kLampMesh ? MeshPages::Single : MeshPages::Split);
        if (!cooked) {
            return std::unexpected(cooked.error());
        }
        const runtime::CookedMesh& mesh = *cooked;
        if (auto added =
                out.add(meshId, AssetType::Mesh, "kmesh", name, runtime::writeCookedMesh(mesh));
            !added) {
            return std::unexpected(added.error());
        }
        if (auto added = cookVariants(out, scale, sceneId, seed, i, shape, meshId, mesh, models);
            !added) {
            return std::unexpected(added.error());
        }
    }
    return triangles;
}

} // namespace

Result<CookRecord> cookStress7b(const CookOptions& options, const Source& source,
                                CookStats& stats) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): view UTF-8 bytes as chars.
    const std::string_view recipe(reinterpret_cast<const char*>(source.bytes.data()),
                                  source.bytes.size());
    const auto doc = json::read(recipe);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const auto* root = yyjson_doc_get_root(doc->get());
    const auto* seedValue = yyjson_obj_get(root, "seed");
    const auto* scaleValue = yyjson_obj_get(root, "scale");
    if (!yyjson_is_uint(seedValue) || yyjson_get_uint(seedValue) > UINT32_MAX ||
        !yyjson_is_str(scaleValue) || yyjson_obj_size(root) != 2) {
        return makeError(ErrorCode::InvalidArgument,
                         "Stress-7b requires a uint32 seed and a scale");
    }
    const std::string_view profile(yyjson_get_str(scaleValue), yyjson_get_len(scaleValue));
    if (profile != "full" && profile != "small") {
        return makeError(ErrorCode::InvalidArgument, "Stress-7b scale must be full or small");
    }
    const auto seed = static_cast<std::uint32_t>(yyjson_get_uint(seedValue));
    const auto& scale = profile == "full" ? kFull : kSmall;

    Output out{&options, &stats, {.key = source.key, .entries = {}, .dependencies = {}}};
    std::vector<Guid> models((scale.variants * kMeshCount) + 1);
    const auto triangles = cookModels(out, scale, source.guid, seed, models);
    if (!triangles) {
        return std::unexpected(triangles.error());
    }
    if (*triangles < scale.minTriangles) {
        return makeError(ErrorCode::InvalidArgument,
                         "Stress-7b triangle count below recipe minimum");
    }
    auto registry = runtime::parseSceneJson(scene(scale, seed, models));
    if (!registry) {
        return std::unexpected(registry.error());
    }
    if (auto added = out.add(source.guid, AssetType::Scene, "kscene", "stress7b",
                             runtime::writeCookedScene(*registry), std::move(models));
        !added) {
        return std::unexpected(added.error());
    }
    if (auto written =
            platform::writeFileAtomic(options.outDir / "stress7b.cameras.json", bytesOf(paths()));
        !written) {
        return std::unexpected(written.error());
    }
    logInfo("Stress-7b: {} unique triangles, {} instances ({} emissive), {} textures", *triangles,
            scale.instances, scale.emissive, 3 * scale.variants * kMeshCount);
    return std::move(out.record);
}

} // namespace kagami::cooker
