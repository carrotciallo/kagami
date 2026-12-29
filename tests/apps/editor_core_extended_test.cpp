// SPDX-License-Identifier: Apache-2.0
// CPU unit tests for extended editor core modules (ED1–ED7, RFC 0006 §7).

#include "asset_browser.hpp"
#include "cook_service.hpp"
#include "gizmo.hpp"
#include "journal.hpp"
#include "packager.hpp"
#include "prefab_edits.hpp"
#include "project.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>

namespace {

namespace ed = kagami::editor;
namespace rt = kagami::runtime;

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(std::string_view tag) {
        path = std::filesystem::temp_directory_path() /
               ("kagami-ed-ext-" + std::string(tag) + "-" +
                std::to_string(kagami::platform::monotonicNanoseconds()));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;
};

[[nodiscard]] std::string readFileText(const std::filesystem::path& path) {
    const auto bytes = kagami::platform::readFile(path);
    REQUIRE_MESSAGE(bytes.has_value(), path.string());
    return {// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): UTF-8 fixture text
            reinterpret_cast<const char*>(bytes->data()), bytes->size()};
}

void writeFileText(const std::filesystem::path& path, std::string_view text) {
    std::filesystem::create_directories(path.parent_path());
    REQUIRE(kagami::platform::writeFileAtomic(path, std::as_bytes(std::span(text))).has_value());
}

// --- ED1: EditJournal -------------------------------------------------------------------------

TEST_CASE("EditJournal: append, recover latest, tolerate truncated crash tail, clear") {
    const TempDir temp("journal");
    const std::filesystem::path scenePath = temp.path / "source" / "level.scene.json";
    const std::filesystem::path stateRoot = temp.path / "state";

    auto journal = ed::EditJournal::open(scenePath, stateRoot);
    REQUIRE(journal.has_value());
    CHECK_FALSE(journal->recoverLatest().has_value());
    CHECK(journal->path().string().find("source") == std::string::npos);

    REQUIRE(journal->append("Move Lamp", "user", R"({"entities":[{"id":1}]})").has_value());
    REQUIRE(journal->append("Rotate Lamp", "mcp-agent", R"({"entities":[{"id":2}]})").has_value());

    const auto latest = journal->recoverLatest();
    REQUIRE(latest.has_value());
    CHECK(latest->sceneText == R"({"entities":[{"id":2}]})");
    CHECK(latest->name == "Rotate Lamp");
    CHECK(latest->author == "mcp-agent");

    // Simulate power cut / crash leaving a truncated JSON line at the end.
    {
        std::ofstream out(journal->path(), std::ios::binary | std::ios::app);
        out << R"({"timestamp":999,"author":"user","name":"Crash","sceneText":"half-writ)";
    }
    const auto afterCrash = journal->recoverLatest();
    REQUIRE(afterCrash.has_value());
    CHECK(afterCrash->sceneText == R"({"entities":[{"id":2}]})");

    // What comes after the crash must not join the cut line.
    REQUIRE(journal->append("After", "user", R"({"entities":[{"id":3}]})").has_value());
    REQUIRE(journal->append("Again", "user", R"({"entities":[{"id":2}]})").has_value());
    const auto afterAppend = journal->recoverLatest();
    REQUIRE(afterAppend.has_value());
    CHECK(afterAppend->name == "Again");

    // Simulate a syntactically valid line with a corrupted hash.
    {
        std::ofstream out(journal->path(), std::ios::binary | std::ios::app);
        out << R"({"timestamp":1000,"author":"user","name":"Bad","sceneText":"{}","hash":1})"
            << "\n";
    }
    const auto afterCorrupt = journal->recoverLatest();
    REQUIRE(afterCorrupt.has_value());
    CHECK(afterCorrupt->sceneText == R"({"entities":[{"id":2}]})");

    REQUIRE(journal->clear().has_value());
    CHECK_FALSE(journal->recoverLatest().has_value());
}

// --- ED1: GizmoController ---------------------------------------------------------------------

TEST_CASE("GizmoController: perspective and orthographic projection, hit testing, drags and snap") {
    const ed::ViewProjection persp{.cameraPos = {0.0, 0.0, 5.0},
                                   .cameraRot = {0.0F, 0.0F, 0.0F, 1.0F},
                                   .width = 1000.0F,
                                   .height = 1000.0F,
                                   .verticalFov = kagami::kPi * 0.5F,
                                   .nearPlane = 0.05F,
                                   .orthographicHeight = 0.0F};
    const ed::ViewProjection ortho{.cameraPos = {0.0, 0.0, 5.0},
                                   .cameraRot = {0.0F, 0.0F, 0.0F, 1.0F},
                                   .width = 1000.0F,
                                   .height = 1000.0F,
                                   .verticalFov = kagami::kPi * 0.5F,
                                   .nearPlane = 0.05F,
                                   .orthographicHeight = 10.0F};

    const kagami::Vec3d pivot{0.0, 0.0, 0.0};
    const kagami::Quat identity{0.0F, 0.0F, 0.0F, 1.0F};

    // Projection center & behind-camera check.
    const auto pCenter = persp.project(pivot);
    REQUIRE(pCenter.has_value());
    if (!pCenter) {
        return;
    }
    CHECK(pCenter->x == doctest::Approx(500.0F));
    CHECK(pCenter->y == doctest::Approx(500.0F));
    CHECK_FALSE(persp.project({0.0, 0.0, 6.0}).has_value());

    // Round-trip screenRay -> project for both perspective and orthographic.
    for (const ed::ViewProjection& view : {persp, ortho}) {
        const kagami::Vec2 px{620.0F, 410.0F};
        const ed::Ray3d ray = view.screenRay(px);
        const kagami::Vec3d sample{ray.origin.x + (ray.dir.x * 4.0),
                                   ray.origin.y + (ray.dir.y * 4.0),
                                   ray.origin.z + (ray.dir.z * 4.0)};
        const auto back = view.project(sample);
        REQUIRE(back.has_value());
        if (!back) {
            return;
        }
        CHECK(back->x == doctest::Approx(px.x).epsilon(1e-3));
        CHECK(back->y == doctest::Approx(px.y).epsilon(1e-3));
    }

    ed::GizmoController gizmo;
    gizmo.setMode(ed::GizmoMode::Move);
    gizmo.setSpace(ed::GizmoSpace::World);

    // Hit test +X shaft in perspective.
    const double scale = persp.worldScaleAt(pivot);
    const auto xMid = persp.project({scale * 0.65, 0.0, 0.0});
    REQUIRE(xMid.has_value());
    if (!xMid) {
        return;
    }
    CHECK(gizmo.hitTest(persp, pivot, identity, *xMid) == ed::GizmoAxis::X);

    // Hit test XY plane handle.
    const auto xyCenter = persp.project({scale * 0.32, scale * 0.32, 0.0});
    REQUIRE(xyCenter.has_value());
    if (!xyCenter) {
        return;
    }
    CHECK(gizmo.hitTest(persp, pivot, identity, *xyCenter) == ed::GizmoAxis::XY);

    // Move drag along +X in orthographic (100 px == 1.0 m since height 1000 px == 10 m).
    gizmo.beginDrag(ortho, ed::GizmoAxis::X, pivot, identity, {1, 1, 1}, {550.0F, 500.0F});
    CHECK(gizmo.dragging());
    const ed::DragDelta freeMove = gizmo.updateDrag(ortho, {687.0F, 500.0F}, {.enabled = false});
    CHECK(freeMove.translation.x == doctest::Approx(1.37).epsilon(1e-3));
    CHECK(freeMove.translation.y == doctest::Approx(0.0).epsilon(1e-4));

    const ed::DragDelta snappedMove =
        gizmo.updateDrag(ortho, {687.0F, 500.0F}, {.enabled = true, .moveStep = 0.25});
    CHECK(snappedMove.translation.x == doctest::Approx(1.25).epsilon(1e-3));
    gizmo.endDrag();
    CHECK_FALSE(gizmo.dragging());

    // Rotate drag around Z by ~40 deg, snapped to 15 deg -> 45 deg.
    gizmo.setMode(ed::GizmoMode::Rotate);
    const auto rStart = ortho.project({1.0, 0.0, 0.0});
    const auto rEnd = ortho.project({std::cos(0.70), std::sin(0.70), 0.0});
    REQUIRE(rStart.has_value());
    REQUIRE(rEnd.has_value());
    if (!rStart || !rEnd) {
        return;
    }
    gizmo.beginDrag(ortho, ed::GizmoAxis::Z, pivot, identity, {1, 1, 1}, *rStart);
    const ed::DragDelta freeRot = gizmo.updateDrag(ortho, *rEnd, {.enabled = false});
    const float freeAngle = 2.0F * std::atan2(freeRot.rotation.z, freeRot.rotation.w);
    CHECK(freeAngle == doctest::Approx(0.70F).epsilon(1e-2));

    const ed::DragDelta snapRot =
        gizmo.updateDrag(ortho, *rEnd, {.enabled = true, .rotateDegrees = 15.0F});
    const float snapAngle = 2.0F * std::atan2(snapRot.rotation.z, snapRot.rotation.w);
    CHECK(snapAngle == doctest::Approx(45.0F * kagami::kPi / 180.0F).epsilon(1e-2));
    gizmo.endDrag();

    // Scale hit test & uniform snapped drag.
    gizmo.setMode(ed::GizmoMode::Scale);
    CHECK(gizmo.hitTest(ortho, pivot, identity, *pCenter) == ed::GizmoAxis::Uniform);
    gizmo.beginDrag(ortho, ed::GizmoAxis::Uniform, pivot, identity, {1, 1, 1}, {500.0F, 500.0F});
    const ed::DragDelta snapScale =
        gizmo.updateDrag(ortho, {560.0F, 500.0F}, {.enabled = true, .scaleStep = 0.25F});
    CHECK(snapScale.scale.x == doctest::Approx(1.5F));
    CHECK(snapScale.scale.y == doctest::Approx(1.5F));
    CHECK(snapScale.scale.z == doctest::Approx(1.5F));
    gizmo.endDrag();

    // Geometry generation for all three modes.
    for (const ed::GizmoMode mode :
         {ed::GizmoMode::Move, ed::GizmoMode::Rotate, ed::GizmoMode::Scale}) {
        gizmo.setMode(mode);
        const auto segs =
            gizmo.buildGeometry(persp, pivot, identity, ed::GizmoAxis::X, ed::GizmoAxis::None);
        CHECK_FALSE(segs.empty());
    }
}

// --- ED2: Project & RecentProjects ------------------------------------------------------------

TEST_CASE("Project: create templates, open, and RecentProjects persistence") {
    const TempDir temp("project");

    for (const auto& [tpl, name] :
         {std::pair{ed::ProjectTemplate::Empty, "Empty Sample"},
          std::pair{ed::ProjectTemplate::LitRoom, "Lit Room"},
          std::pair{ed::ProjectTemplate::DioramaStarter, "Diorama Toy"}}) {
        const std::filesystem::path dir = temp.path / name;
        const auto created = ed::createProject(dir, name, tpl);
        REQUIRE_MESSAGE(created.has_value(), (created ? "" : created.error().message));
        CHECK(created->title == name);
        CHECK(created->startScene == "main");
        CHECK(std::filesystem::exists(created->gameFile));
        CHECK(std::filesystem::exists(dir / "main.scene.json"));
        CHECK(std::filesystem::exists(dir / "main.scene.json.meta.json"));

        // Starter scene must parse cleanly with the runtime scene parser.
        const auto parsed = rt::parseSceneJson(readFileText(dir / "main.scene.json"));
        REQUIRE_MESSAGE(parsed.has_value(), (parsed ? "" : parsed.error().message));

        // A second scene stands on the same blocks.
        const auto before = ed::scanSourceAssets(dir).size();
        REQUIRE(ed::createScene(dir, "second", tpl).has_value());
        CHECK(ed::scanSourceAssets(dir).size() == before + 1);
        CHECK(ed::findMissingReferences(dir).empty());

        // Open by directory and by explicit .game.json file.
        const auto byDir = ed::openProject(dir);
        REQUIRE(byDir.has_value());
        CHECK(byDir->id == created->id);
        const auto byFile = ed::openProject(created->gameFile);
        REQUIRE(byFile.has_value());
        CHECK(byFile->gameFile == created->gameFile);

        // Refuses to overwrite existing project.
        CHECK_FALSE(ed::createProject(dir, name, tpl).has_value());
    }

    const std::filesystem::path configRoot = temp.path / "config";
    auto recent = ed::RecentProjects::open(configRoot);
    REQUIRE(recent.has_value());
    CHECK(recent->entries().empty());

    for (int i = 0; i < 15; ++i) {
        recent->add(temp.path / ("proj-" + std::to_string(i)));
    }
    CHECK(recent->entries().size() == ed::RecentProjects::kMaxEntries);
    CHECK(recent->entries().front().filename() == "proj-14");

    // Re-adding moves existing entry to front without duplicating.
    recent->add(temp.path / "proj-10");
    CHECK(recent->entries().size() == ed::RecentProjects::kMaxEntries);
    CHECK(recent->entries().front().filename() == "proj-10");
    REQUIRE(recent->save().has_value());

    auto reloaded = ed::RecentProjects::open(configRoot);
    REQUIRE(reloaded.has_value());
    CHECK(reloaded->entries() == recent->entries());

    reloaded->remove(temp.path / "proj-10");
    CHECK(reloaded->entries().size() == ed::RecentProjects::kMaxEntries - 1);
}

// --- ED2: AssetBrowser & CookService ----------------------------------------------------------

TEST_CASE("AssetBrowser: import, meta editing, findUses, missing refs, replaceGuid, CookService") {
    const TempDir temp("assets");
    const std::filesystem::path src = temp.path / "project";
    const std::filesystem::path ext = temp.path / "external" / "hero.luau";
    writeFileText(ext, "return function() end\n");

    const auto imported = ed::importFile(src, ext, "scripts");
    REQUIRE_MESSAGE(imported.has_value(), (imported ? "" : imported.error().message));
    CHECK_FALSE(imported->guid.isNull());
    CHECK(imported->kind == "script");
    CHECK(imported->relativePath == "scripts/hero.luau");
    CHECK(std::filesystem::exists(imported->metaPath));

    // Never overwrites silently.
    CHECK_FALSE(ed::importFile(src, ext, "scripts").has_value());

    // Add a second asset + scene referencing both the imported GUID and a missing GUID.
    const auto ext2 = temp.path / "external" / "alt.luau";
    writeFileText(ext2, "return function() return 1 end\n");
    const auto imported2 = ed::importFile(src, ext2, "scripts");
    REQUIRE(imported2.has_value());

    const kagami::Guid missingGuid = kagami::randomGuid();
    const std::filesystem::path sceneFile = src / "level.scene.json";
    writeFileText(
        sceneFile,
        "{\n  \"schema_version\": " + std::to_string(rt::kSchemaVersion) +
            ",\n  \"entities\": [\n    {\"id\": 1, \"components\": {\"Script\": {\"name\": \"" +
            kagami::toString(imported->guid) +
            "\"}}},\n    {\"id\": 2, \"components\": {\"Script\": {\"name\": \"" +
            kagami::toString(missingGuid) + "\"}}}\n  ]\n}\n");
    const kagami::Guid sceneGuid = kagami::randomGuid();
    writeFileText(src / "level.scene.json.meta.json",
                  "{\n  \"guid\": \"" + kagami::toString(sceneGuid) + "\"\n}\n");

    const auto scanned = ed::scanSourceAssets(src);
    CHECK(scanned.size() == 3);

    const auto uses = ed::findUses(src, imported->guid);
    REQUIRE(uses.size() == 1);
    CHECK(uses.front().file == sceneFile);

    const auto missing = ed::findMissingReferences(src);
    REQUIRE(missing.size() == 1);
    CHECK(missing.front().file == sceneFile);

    const auto replaced = ed::replaceGuidReferences(src, imported->guid, imported2->guid);
    REQUIRE(replaced.has_value());
    CHECK(*replaced == 1);
    CHECK(ed::findUses(src, imported->guid).empty());
    CHECK(ed::findUses(src, imported2->guid).size() == 1);

    const auto thumb =
        ed::thumbnailCachePath(temp.path / "cache", imported->guid, {.high = 1, .low = 0x1234ABCD});
    CHECK(thumb.string().find(kagami::toString(imported->guid)) != std::string::npos);

    // Background CookService: cooks valid assets and reports broken asset without losing good ones.
    const std::filesystem::path outDir = temp.path / "cooked";
    writeFileText(src / "broken.sound.json", "{\"variants\": []}\n");
    writeFileText(src / "broken.sound.json.meta.json",
                  "{\n  \"guid\": \"" + kagami::toString(kagami::randomGuid()) + "\"\n}\n");

    ed::CookService service({.sourceRoot = src, .outDir = outDir});
    service.requestCook();
    service.waitIdle();
    service.requestCook(); // Finds nothing new, and must not hide what the first pass made.
    service.waitIdle();
    CHECK(service.busy()); // Until somebody has seen what failed.

    const auto summary = service.pollCompletion();
    CHECK_FALSE(service.busy());
    REQUIRE(summary.has_value());
    if (!summary) {
        return;
    }
    CHECK_FALSE(summary->fatalError.has_value());
    CHECK(summary->manifestUpdated);
    CHECK(summary->stats.failed == 1);
    REQUIRE(summary->stats.failures.size() == 1);
    CHECK(summary->stats.failures.front().meta == "broken.sound.json.meta.json");
    CHECK(std::ranges::count_if(summary->sources, [](const ed::SourceAsset& source) {
              return !source.error.empty() && source.relativePath == "broken.sound.json";
          }) == 1);
    CHECK(std::filesystem::exists(outDir / "manifest.bin"));

    // Two requests in a row give one or two cooks, as the worker may take the first before the
    // second arrives. The last one finds everything in the cache either way.
    service.requestCook();
    service.requestCook();
    service.waitIdle();
    const auto again = service.pollCompletion();
    CHECK_FALSE(service.busy());
    REQUIRE(again.has_value());
    if (!again) {
        return;
    }
    CHECK_FALSE(again->fatalError.has_value());
    CHECK(again->stats.misses == 0);
    CHECK(again->stats.failed == 1);
}

TEST_CASE("ED7: a new project becomes a package, which replaces only packages of its game") {
    const TempDir temp("package");
    const auto project =
        ed::createProject(temp.path / "game", "Little game", ed::ProjectTemplate::LitRoom);
    REQUIRE(project.has_value());
    const std::filesystem::path cooked = temp.path / "cooked";
    ed::CookService service({.sourceRoot = project->root, .outDir = cooked});
    service.requestCook();
    service.waitIdle();

    CHECK(ed::findPlayers(std::vector{temp.path}).empty());
    const std::filesystem::path kit = temp.path / "players" / "linux";
    for (const char* name :
         {"kagami_player", "shaders/a.spv", "LICENSE", "THIRD_PARTY_NOTICES.txt"}) {
        writeFileText(kit / name, "GLIBC_2.38");
    }
    const auto players = ed::findPlayers(std::vector{temp.path / "nothing", temp.path / "players"});
    REQUIRE(players.size() == 1);
    CHECK(players.front().platform == kagami::exporter::Platform::Linux);

    const std::filesystem::path assets = KAGAMI_ASSET_DIR;
    ed::PackageRequest request{.project = *project,
                               .cooked = cooked,
                               .broken = {},
                               .hrtf = assets / "audio" / "fabian.khrtf",
                               .engineLicenses = assets / "licenses.json",
                               .out = temp.path / "out"};
    const auto package = ed::writePackage(request, players.front());
    REQUIRE_MESSAGE(package.has_value(), (package ? "" : package.error().message));
    CHECK_FALSE(package->credited);
    CHECK(std::filesystem::exists(package->directory / "data" / "game.json"));
    CHECK(std::filesystem::exists(package->directory / "data" / "assets" / "manifest.bin"));
    CHECK(std::filesystem::exists(package->directory / "licenses" / "KAGAMI_LICENSE"));

    writeFileText(package->directory / "old.txt", "of the last package");
    CHECK(ed::writePackage(request, players.front()).has_value());
    CHECK_FALSE(std::filesystem::exists(package->directory / "old.txt"));

    // The last good version of an asset does not ship; a broken one that does not ship is no
    // matter.
    const auto sources = ed::scanSourceAssets(project->root, {});
    const auto scene = std::ranges::find(sources, "scene", &ed::SourceAsset::kind);
    REQUIRE(scene != sources.end());
    request.broken = {*scene};
    request.broken.front().error = "broken";
    writeFileText(package->directory / "old.txt", "of the last package");
    const auto refused = ed::writePackage(request, players.front());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message.contains("broken"));
    CHECK(std::filesystem::exists(package->directory / "old.txt"));
    request.broken.front().guid = kagami::randomGuid();
    request.broken.front().sourcePath = "/nowhere/else.scene.json";
    CHECK(ed::writePackage(request, players.front()).has_value());
    request.broken.clear();

    // The editor ended after it had put the package aside.
    const std::filesystem::path aside = package->directory.string() + ".old";
    std::filesystem::rename(package->directory, aside);
    CHECK(ed::writePackage(request, players.front()).has_value());
    CHECK_FALSE(std::filesystem::exists(aside));

    std::filesystem::remove(package->directory / "data" / "game.json");
    CHECK_FALSE(ed::writePackage(request, players.front()).has_value());
    CHECK(std::filesystem::exists(package->directory / "README.txt"));
    CHECK(std::ranges::distance(std::filesystem::directory_iterator(request.out)) == 1);
}

// --- ED4: Groups & PrefabEdits ----------------------------------------------------------------

TEST_CASE("PrefabEdits: byte-preserving groups, prefab instances, overrides, revert and apply") {
    const std::string kScene = R"({
  "schema_version": 33,
  "resources": { "Fog": { "density" : 1e-2 } },
  "entities": [
    { "id": 1, "components": { "Name": {"value": "floor"}, "Transform": {"position": [1.0, 2, 3]} } },
    { "id": 2, "components": { "Name": {"value": "lamp"}, "Light": {"kind": "Spot", "intensity": 100.0} } }
  ]
}
)";

    const auto g1 = ed::addGroup(kScene, "Props");
    REQUIRE(g1.has_value());
    CHECK(g1->find(R"("Fog": { "density" : 1e-2 })") != std::string::npos);
    CHECK(g1->find(R"("position": [1.0, 2, 3])") != std::string::npos);

    const auto g2 = ed::setEntityGroup(*g1, 2, 1);
    REQUIRE(g2.has_value());
    const auto groups = kagami::runtime::parseSceneMetadata(*g2);
    REQUIRE(groups.has_value());
    REQUIRE(groups->groups.size() == 1);
    CHECK(groups->groups.front().name == "Props");
    CHECK(groups->groups.front().members == std::vector<std::uint64_t>{2});

    const kagami::Guid prefabGuid = kagami::randomGuid();
    const auto p1 = ed::addPrefabInstance(
        *g2, {.name = "Cabinet A", .prefab = prefabGuid, .position = {1.5, 0.0, -2.0}, .group = 1});
    REQUIRE(p1.has_value());

    const auto p2 = ed::setPrefabOverride(*p1, 1, 2, "Light", R"({"intensity": 500})");
    REQUIRE(p2.has_value());

    const auto scene = kagami::runtime::parseSceneMetadata(*p2);
    REQUIRE(scene.has_value());
    REQUIRE(scene->prefabs.size() == 1);
    CHECK(scene->prefabs.front().prefab == prefabGuid);
    REQUIRE(scene->prefabs.front().overridesJson.contains(2));

    // Apply overrides to prefab source: entity 1 stays byte-for-byte identical, entity 2 gets 500.
    const auto applied =
        ed::applyPrefabOverridesToSource(kScene, scene->prefabs.front().overridesJson);
    REQUIRE(applied.has_value());
    CHECK(applied->find(R"("position": [1.0, 2, 3])") != std::string::npos);
    CHECK(applied->find(R"("intensity": 500)") != std::string::npos);
    CHECK(applied->find(R"("kind": "Spot")") != std::string::npos);

    // Revert override cleans up overrides object.
    const auto reverted = ed::revertPrefabOverride(*p2, 1, 2, "Light");
    REQUIRE(reverted.has_value());
    const auto prefabsAfter = kagami::runtime::parseSceneMetadata(*reverted);
    REQUIRE(prefabsAfter.has_value());
    CHECK(prefabsAfter->prefabs.front().overridesJson.empty());
}

} // namespace
