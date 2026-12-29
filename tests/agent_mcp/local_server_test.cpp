// SPDX-License-Identifier: Apache-2.0
// Local MCP server approval workflow, drag deferral, shared history EditHook and asset_import
// tool validation/delegation (RFC 0006 §3.5, §3.7, #475, #476).
#include "room_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/agent_mcp/local_server.hpp>
#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/platform/ipc.hpp>

#include <doctest/doctest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace kagami::agent_mcp {
namespace {

/// Pumps `server` until `predicate(totalProcessed)` returns true or `timeoutMs` elapses.
template <typename Predicate>
bool pumpUntil(LocalMcpServer& server, bool userDragging, const Predicate& predicate,
               int timeoutMs = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::size_t totalProcessed = 0;
    for (;;) {
        totalProcessed += server.pump(userDragging);
        if (predicate(totalProcessed)) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

struct RecordedEdit {
    std::string author;
    std::string toolName;
    std::uint32_t beforeCount = 0;
    std::uint32_t afterCount = 0;
};

struct EditRecorder {
    std::vector<RecordedEdit> edits;
    bool rejectNext = false;

    static Result<void> onChanged(void* context, std::string_view author, std::string_view toolName,
                                  const runtime::Registry& before, const runtime::Registry& after) {
        auto* self = static_cast<EditRecorder*>(context);
        if (self->rejectNext) {
            self->rejectNext = false;
            return makeError(ErrorCode::InvalidArgument, "rejected by document hook");
        }
        self->edits.push_back(RecordedEdit{.author = std::string(author),
                                           .toolName = std::string(toolName),
                                           .beforeCount = before.size(),
                                           .afterCount = after.size()});
        return {};
    }
};

struct ImportRecorder {
    std::vector<AssetImportRequest> requests;
    Guid returnGuid = {.high = 0x1122334455667788ULL, .low = 0x99aabbccddeeff00ULL};

    static Result<AssetImportResult> onImport(void* context, const AssetImportRequest& request) {
        auto* self = static_cast<ImportRecorder*>(context);
        self->requests.push_back(request);
        return AssetImportResult{.guid = self->returnGuid,
                                 .relativePath = request.targetRelativePath,
                                 .cooked = request.cook,
                                 .cookMessage = request.cook ? "cooked ok" : "copied only"};
    }
};

} // namespace

TEST_CASE("LocalMcpServer gates pending clients until approved or denied") {
    const test::ScratchDir scratch("mcp-local-approval");
    const std::filesystem::path endpoint = scratch.path() / "mcp.sock";

    Room room;
    auto server =
        LocalMcpServer::bind(endpoint, SessionTargets{.world = &room.world, .assets = &room.assets},
                             Policy{.perception = true, .sceneEdit = true, .assetWrite = false});
    REQUIRE(server.has_value());

    auto client = platform::LocalClient::connect(endpoint);
    REQUIRE(client.has_value());

    REQUIRE(
        client
            ->send(
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientInfo":{"name":"test-agent","version":"1.0"}}})")
            .has_value());
    REQUIRE(client->send(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})").has_value());

    REQUIRE(pumpUntil(*server, false, [&](std::size_t) {
        const auto list = server->clients();
        return list.size() == 1 && list[0].pendingMessages == 2;
    }));

    const auto pending = server->clients();
    REQUIRE(pending.size() == 1);
    CHECK(pending[0].name == "test-agent");
    CHECK(pending[0].approval == ClientApproval::Pending);
    CHECK(pending[0].pendingMessages == 2);

    // Pending clients receive no replies before approval.
    const auto blocked = client->readLine(25);
    REQUIRE(blocked.has_value());
    CHECK_FALSE(blocked->has_value());

    // Approving lets queued initialize + tools/list run on the next pump.
    REQUIRE(server->setApproval(pending[0].id, ClientApproval::Approved).has_value());
    CHECK(server->pump(false) == 2);

    const auto initReply = client->readLine(1000);
    REQUIRE(initReply.has_value());
    REQUIRE(initReply->has_value());
    if (!initReply || !initReply->has_value()) {
        return;
    }
    const std::string& initLine = **initReply;
    CHECK(initLine.contains(R"("id":1)"));
    CHECK(initLine.contains(R"("protocolVersion")"));

    // The list is larger than a pipe takes at once.
    Result<std::optional<std::string>> listReply = std::nullopt;
    CHECK(pumpUntil(*server, false, [&](std::size_t) {
        listReply = client->readLine(1);
        return !listReply || listReply->has_value();
    }));
    REQUIRE(listReply.has_value());
    REQUIRE(listReply->has_value());
    if (!listReply || !listReply->has_value()) {
        return;
    }
    const std::string& listLine = **listReply;
    CHECK(listLine.contains(R"("id":2)"));
    CHECK(listLine.contains(R"("scene_describe")"));

    // Denied clients receive an error and never execute tools.
    auto deniedClient = platform::LocalClient::connect(endpoint);
    REQUIRE(deniedClient.has_value());
    REQUIRE(deniedClient->send(R"({"jsonrpc":"2.0","id":9,"method":"ping"})").has_value());
    REQUIRE(pumpUntil(*server, false, [&](std::size_t) {
        const auto list = server->clients();
        return list.size() == 2 && list[1].pendingMessages == 1;
    }));
    const std::uint64_t secondId = server->clients()[1].id;
    REQUIRE(server->setApproval(secondId, ClientApproval::Denied).has_value());
    const auto deniedReply = deniedClient->readLine(1000);
    REQUIRE(deniedReply.has_value());
    REQUIRE(deniedReply->has_value());
    if (!deniedReply || !deniedReply->has_value()) {
        return;
    }
    CHECK((**deniedReply).contains("denied"));
}

TEST_CASE("LocalMcpServer defers mutating tools during drag and runs them on release") {
    const test::ScratchDir scratch("mcp-local-drag");
    const std::filesystem::path endpoint = scratch.path() / "mcp.sock";

    Room room;
    EditRecorder recorder;
    auto server = LocalMcpServer::bind(
        endpoint,
        SessionTargets{
            .world = &room.world,
            .assets = &room.assets,
            .editHook = {.context = &recorder, .onSceneChanged = &EditRecorder::onChanged}},
        Policy{.perception = true, .sceneEdit = true});
    REQUIRE(server.has_value());

    auto client = platform::LocalClient::connect(endpoint);
    REQUIRE(client.has_value());
    REQUIRE(
        client
            ->send(
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientInfo":{"name":"drag-bot"}}})")
            .has_value());
    REQUIRE(pumpUntil(*server, false, [&](std::size_t) {
        const auto list = server->clients();
        return list.size() == 1 && list[0].pendingMessages == 1;
    }));
    const std::uint64_t clientId = server->clients()[0].id;
    REQUIRE(server->setApproval(clientId, ClientApproval::Approved).has_value());
    REQUIRE(pumpUntil(*server, false, [&](std::size_t processed) { return processed >= 1; }));
    const auto initReply = client->readLine(1000);
    REQUIRE(initReply.has_value());
    REQUIRE(initReply->has_value());

    // Send one mutating call and one read-only call while the user is dragging.
    REQUIRE(
        client
            ->send(
                R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"entity_spawn","arguments":{"name":"cube","components":{"Transform":{}}}}})")
            .has_value());
    REQUIRE(
        client
            ->send(
                R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"scene_describe","arguments":{}}})")
            .has_value());

    // During drag, scene_describe executes immediately while entity_spawn waits.
    REQUIRE(pumpUntil(*server, /*userDragging=*/true, [&](std::size_t processed) {
        const auto list = server->clients();
        return processed >= 1 && list.size() == 1 && list[0].pendingMessages == 1;
    }));
    const auto describeReply = client->readLine(1000);
    REQUIRE(describeReply.has_value());
    REQUIRE(describeReply->has_value());
    if (!describeReply || !describeReply->has_value()) {
        return;
    }
    CHECK((**describeReply).contains(R"("id":11)"));
    CHECK(room.world.registry().size() == 0);
    CHECK(recorder.edits.empty());

    // When the drag ends, the deferred entity_spawn runs on the first pump(false).
    CHECK(server->pump(/*userDragging=*/false) == 1);
    const auto spawnReply = client->readLine(1000);
    REQUIRE(spawnReply.has_value());
    REQUIRE(spawnReply->has_value());
    if (!spawnReply || !spawnReply->has_value()) {
        return;
    }
    CHECK((**spawnReply).contains(R"("id":10)"));
    CHECK(room.world.registry().size() == 1);
    REQUIRE(recorder.edits.size() == 1);
    CHECK(recorder.edits[0].author == "drag-bot");
    CHECK(recorder.edits[0].toolName == "entity_spawn");
    CHECK(recorder.edits[0].beforeCount == 0);
    CHECK(recorder.edits[0].afterCount == 1);
}

TEST_CASE("LocalMcpServer undoes the transaction of a client that loses the right to it") {
    const test::ScratchDir scratch("mcp-local-owner");
    const std::filesystem::path endpoint = scratch.path() / "mcp.sock";
    Room room;
    auto server = LocalMcpServer::bind(
        endpoint, SessionTargets{.world = &room.world, .assets = &room.assets}, Policy{});
    REQUIRE(server.has_value());
    auto client = platform::LocalClient::connect(endpoint);
    REQUIRE(client.has_value());
    REQUIRE(pumpUntil(*server, false, [&](std::size_t) { return server->clients().size() == 1; }));
    const std::uint64_t id = server->clients()[0].id;

    const auto open = [&] {
        REQUIRE(server->setApproval(id, ClientApproval::Approved, Policy{}).has_value());
        for (
            const char* message :
            {R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"txn_begin"}})",
             R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"entity_spawn","arguments":{"name":"cube","components":{"Transform":{}}}}})"}) {
            REQUIRE(client->send(message).has_value());
        }
        REQUIRE(pumpUntil(*server, false,
                          [&](std::size_t) { return room.world.registry().size() == 1; }));
        REQUIRE(room.world.transactionOpen());
    };
    const auto undone = [&] {
        CHECK_FALSE(room.world.transactionOpen());
        CHECK(room.world.registry().size() == 0);
        CHECK_FALSE(server->abortTransaction()); // Nobody owns one.
    };
    open();
    REQUIRE(server->setApproval(id, ClientApproval::Approved, Policy{.sceneEdit = false}));
    undone();
    open();
    REQUIRE(server->setApproval(id, ClientApproval::Denied, Policy{.sceneEdit = false}));
    undone();
    open();
    server->disconnectClient(id);
    undone();
}

TEST_CASE(
    "A session in an editor has no game, saves its document and hears of an aborted transaction") {
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world.has_value());
    runtime::AssetLibrary assets;
    EditRecorder recorder;
    int saves = 0;
    Session session(SessionTargets{.world = &*world,
                                   .assets = &assets,
                                   .editHook = {.context = &recorder,
                                                .onSceneChanged = &EditRecorder::onChanged},
                                   .saveHook = {.context = &saves,
                                                .save = [](void* context) -> Result<std::string> {
                                                    ++*static_cast<int*>(context);
                                                    return "scenes/room.scene.json";
                                                }},
                                   .editing = true},
                    Policy{.assetWrite = true});
    CHECK_FALSE(world->journaling());
    const std::string listed = session.toolsJson();
    CHECK(listed.contains("\"entity_spawn\""));
    for (const std::string_view absent : {"sim_step", "level_load", "script_load", "ui_activate"}) {
        CAPTURE(absent);
        CHECK_FALSE(listed.contains(std::format("\"{}\"", absent)));
    }
    CHECK(session.callTool("sim_step", R"({"ticks":1})").json.contains("running game"));

    CHECK(session.callTool("scene_save", R"({"path":"a.json"})").isError);
    CHECK(saves == 0);
    const ToolOutput saved = session.callTool("scene_save", "{}");
    CHECK_FALSE(saved.isError);
    CHECK(saved.json.contains("scenes/room.scene.json"));
    CHECK(saves == 1);

    constexpr std::string_view kSpawn = R"({"name":"a","components":{"Transform":{}}})";
    REQUIRE_FALSE(session.callTool("txn_begin", "{}").isError);
    REQUIRE_FALSE(session.callTool("entity_spawn", kSpawn).isError);
    session.abortTransaction();
    CHECK(world->registry().size() == 0);
    // The rest of the transaction must not land as edits of their own.
    CHECK(session.callTool("entity_spawn", kSpawn).json.contains("rolled back"));
    CHECK(session.callTool("txn_commit", "{}").json.contains("rolled back"));
    CHECK(recorder.edits.empty());
    CHECK_FALSE(session.callTool("entity_spawn", kSpawn).isError);
    CHECK(recorder.edits.size() == 1);
}

TEST_CASE("EditHook fires on single edits and txn_commit and rolls back on hook error") {
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world.has_value());
    runtime::AssetLibrary assets;
    EditRecorder recorder;
    Session session(SessionTargets{.world = &*world,
                                   .assets = &assets,
                                   .editHook = {.context = &recorder,
                                                .onSceneChanged = &EditRecorder::onChanged},
                                   .clientName = "claude"},
                    Policy{});

    // Single edit triggers hook with before/after registries.
    const ToolOutput spawned = session.callTool(
        "entity_spawn",
        R"({"name":"floor","components":{"Transform":{"position":[0,-0.5,0]},"RigidBody":{"motion":"Static","halfExtents":[20,0.5,20]}}})");
    REQUIRE_FALSE(spawned.isError);
    REQUIRE(recorder.edits.size() == 1);
    CHECK(recorder.edits[0].author == "claude");
    CHECK(recorder.edits[0].toolName == "entity_spawn");
    CHECK(recorder.edits[0].beforeCount == 0);
    CHECK(recorder.edits[0].afterCount == 1);

    // Rejected single edit rolls back the world completely.
    recorder.rejectNext = true;
    const ToolOutput refused =
        session.callTool("entity_spawn", R"({"name":"ghost","components":{"Transform":{}}})");
    CHECK(refused.isError);
    CHECK(refused.json.contains("rejected by document hook"));
    CHECK(world->registry().size() == 1);
    CHECK_FALSE(world->transactionOpen());

    // Transaction batches edits into one hook invocation on txn_commit.
    REQUIRE_FALSE(session.callTool("txn_begin", "{}").isError);
    REQUIRE_FALSE(
        session
            .callTool(
                "entity_spawn",
                R"({"name":"a","components":{"Transform":{"position":[0,3,0]},"RigidBody":{"motion":"Static","halfExtents":[0.5,0.5,0.5]}}})")
            .isError);
    REQUIRE_FALSE(
        session
            .callTool(
                "entity_spawn",
                R"({"name":"b","components":{"Transform":{"position":[2,3,0]},"RigidBody":{"motion":"Static","halfExtents":[0.5,0.5,0.5]}}})")
            .isError);
    CHECK(recorder.edits.size() == 1); // Not invoked until commit.
    REQUIRE_FALSE(session.callTool("txn_commit", "{}").isError);
    REQUIRE(recorder.edits.size() == 2);
    CHECK(recorder.edits[1].author == "claude");
    CHECK(recorder.edits[1].toolName == "txn_commit");
    CHECK(recorder.edits[1].beforeCount == 1);
    CHECK(recorder.edits[1].afterCount == 3);

    // A hook error on txn_commit rolls back the entire transaction.
    REQUIRE_FALSE(session.callTool("txn_begin", "{}").isError);
    REQUIRE_FALSE(
        session.callTool("entity_spawn", R"({"name":"c","components":{"Transform":{}}})").isError);
    recorder.rejectNext = true;
    const ToolOutput commitFailed = session.callTool("txn_commit", "{}");
    CHECK(commitFailed.isError);
    CHECK_FALSE(world->transactionOpen());
    CHECK(world->registry().size() == 3);

    // layout_row outside a transaction invokes the hook once as "layout_row".
    std::vector<std::uint64_t> boxIds;
    for (const runtime::Entity e : world->registry().entities()) {
        const std::string_view name = runtime::nameOf(world->registry(), e);
        if (name == "a" || name == "b") {
            boxIds.push_back(e.packed());
        }
    }
    REQUIRE(boxIds.size() == 2);
    const ToolOutput rowOut = session.callTool(
        "layout_row",
        std::format(R"({{"ids":[{},{}],"start":[-2,0],"direction":[1,0],"spacing":2}})", boxIds[0],
                    boxIds[1]));
    REQUIRE_FALSE(rowOut.isError);
    REQUIRE(recorder.edits.size() == 3);
    CHECK(recorder.edits[2].toolName == "layout_row");
}

TEST_CASE("asset_import validates paths, blocks escapes and delegates to AssetImportHook") {
    const test::ScratchDir scratch("mcp-asset-import");
    const std::filesystem::path project = scratch.path() / "project";
    const std::filesystem::path external = scratch.path() / "external";
    std::filesystem::create_directories(project / "models");
    std::filesystem::create_directories(external);

    const std::filesystem::path glbSource = external / "hero.glb";
    {
        std::ofstream file(glbSource, std::ios::binary);
        file << "glTF";
    }
    const std::filesystem::path badExtSource = external / "tool.exe";
    {
        std::ofstream file(badExtSource, std::ios::binary);
        file << "MZ";
    }

    // Without AssetWrite capability, asset_import is neither listed nor runnable.
    {
        Room readOnly(Policy{.assetWrite = false, .projectRoot = project});
        CHECK_FALSE(readOnly.session.toolsJson().contains("\"asset_import\""));
        CHECK(readOnly
                  .error("asset_import",
                         std::format(R"({{"source_path":"{}"}})", glbSource.generic_string()))
                  .contains("asset write capability"));
    }

    // Without a host hook attached, valid inputs report unsupported.
    {
        Room noHook(Policy{.assetWrite = true, .projectRoot = project});
        CHECK(noHook.session.toolsJson().contains("\"asset_import\""));
        CHECK(noHook
                  .error("asset_import",
                         std::format(R"({{"source_path":"{}","target_path":"models/hero.glb"}})",
                                     glbSource.generic_string()))
                  .contains("unsupported"));
    }

    // With AssetImportHook attached, validate security boundaries and happy path.
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world.has_value());
    runtime::AssetLibrary assets;
    ImportRecorder importer;
    Session session(SessionTargets{.world = &*world,
                                   .assets = &assets,
                                   .assetImportHook = {.context = &importer,
                                                       .importAsset = &ImportRecorder::onImport}},
                    Policy{.assetWrite = true, .projectRoot = project});

    // Reject missing source, directory source, traversal, absolute path, bad chars and bad ext.
    CHECK(session
              .callTool("asset_import", std::format(R"({{"source_path":"{}"}})",
                                                    (external / "missing.glb").generic_string()))
              .isError);
    CHECK(session
              .callTool("asset_import",
                        std::format(R"({{"source_path":"{}"}})", external.generic_string()))
              .isError);
    for (const std::string_view badTarget :
         {"../escape.glb", "models/../../escape.glb", "/abs/hero.glb", "models/bad name.glb",
          "models/evil.exe", "models/notes.txt", "models//hero.glb"}) {
        CAPTURE(badTarget);
        const ToolOutput out = session.callTool(
            "asset_import", std::format(R"({{"source_path":"{}","target_path":"{}"}})",
                                        glbSource.generic_string(), badTarget));
        CHECK(out.isError);
        CHECK(out.json.contains("rejected"));
    }
    CHECK(session
              .callTool("asset_import",
                        std::format(R"({{"source_path":"{}"}})", badExtSource.generic_string()))
              .isError);

#ifndef _WIN32
    std::filesystem::create_directory_symlink(external, project / "escape_link");
    const ToolOutput symlinkOut = session.callTool(
        "asset_import",
        std::format(R"({{"source_path":"{}","target_path":"escape_link/hero.glb"}})",
                    glbSource.generic_string()));
    CHECK(symlinkOut.isError);
    CHECK(symlinkOut.json.contains("outside"));
#endif

    CHECK(importer.requests.empty());

    // Valid import with explicit target_path and cook=false.
    const ToolOutput okExplicit = session.callTool(
        "asset_import",
        std::format(R"({{"source_path":"{}","target_path":"models/sub/hero.glb","cook":false}})",
                    glbSource.generic_string()));
    REQUIRE_FALSE(okExplicit.isError);
    CHECK(okExplicit.json.contains(toString(importer.returnGuid)));
    CHECK(okExplicit.json.contains(R"("relative_path":"models/sub/hero.glb")"));
    CHECK(okExplicit.json.contains(R"("cooked":false)"));
    REQUIRE(importer.requests.size() == 1);
    CHECK(importer.requests[0].source == glbSource);
    CHECK(importer.requests[0].targetRelativePath == "models/sub/hero.glb");
    CHECK_FALSE(importer.requests[0].cook);

    // Valid import with omitted target_path and default cook=true.
    const ToolOutput okDefault = session.callTool(
        "asset_import", std::format(R"({{"source_path":"{}"}})", glbSource.generic_string()));
    REQUIRE_FALSE(okDefault.isError);
    CHECK(okDefault.json.contains(R"("relative_path":"hero.glb")"));
    CHECK(okDefault.json.contains(R"("cooked":true)"));
    REQUIRE(importer.requests.size() == 2);
    CHECK(importer.requests[1].targetRelativePath == "hero.glb");
    CHECK(importer.requests[1].cook);
}

} // namespace kagami::agent_mcp
