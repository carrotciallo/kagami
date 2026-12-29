// SPDX-License-Identifier: Apache-2.0
// Agents that work on the scene with the user (RFC 0006 §3.7): an MCP server of the open project,
// whose edits go through the document, and the command that joins it to an MCP client.
#include "editor.hpp"

#include <kagami/agent_mcp/stdio.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/ipc.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <format>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::editor {

namespace {

using Tone = widgets::Toasts::Tone;
using agent_mcp::ClientApproval;

/// The same for the editor and for joinEditor().
[[nodiscard]] std::filesystem::path endpointOf(const platform::UserDirectories& user,
                                               const std::filesystem::path& root) {
    const std::u8string text = root.generic_u8string();
    return user.cache / std::format("agents-{:016x}.sock", hash64(std::as_bytes(std::span(text))));
}

[[nodiscard]] agent_mcp::Policy policyOf(const Editor& e, AgentAccess access) {
    return {.perception = true,
            .sceneEdit = access == AgentAccess::Edit || access == AgentAccess::Files,
            .assetWrite = access == AgentAccess::Files,
            .projectRoot = e.workspace->info().root};
}

[[nodiscard]] AgentAccess accessOf(const agent_mcp::ClientSummary& client) {
    switch (client.approval) {
    case ClientApproval::Pending:
        return AgentAccess::Asked;
    case ClientApproval::Denied:
        return AgentAccess::Refused;
    case ClientApproval::Approved:
        break;
    }
    if (client.policy.assetWrite) {
        return AgentAccess::Files;
    }
    return client.policy.sceneEdit ? AgentAccess::Edit : AgentAccess::Look;
}

/// An agent has edited the world, which the document follows for once.
[[nodiscard]] Result<void> take(void* context, std::string_view author, std::string_view tool,
                                const runtime::Registry& before, const runtime::Registry& after) {
    Editor& e = *static_cast<Editor*>(context);
    if (!e.file) {
        return makeError(ErrorCode::InvalidArgument, "no scene is open in the editor");
    }
    if (e.play) {
        return makeError(ErrorCode::InvalidArgument,
                         "the user plays the game; the scene can be edited after that");
    }
    const std::string name = std::format("{}: {}", author, tool);
    return e.file->document().adopt(before, after, {.name = name}).transform([&] {
        e.agents->edited = true;
        e.log->add({.source = std::string(author), .text = std::string(tool)});
    });
}

[[nodiscard]] Result<agent_mcp::AssetImportResult>
import(void* context, const agent_mcp::AssetImportRequest& request) {
    Editor& e = *static_cast<Editor*>(context);
    return platform::readFile(request.source)
        .and_then([&](const std::vector<std::byte>& bytes) {
            std::string text(bytes.size(), '\0');
            std::ranges::transform(bytes, text.begin(),
                                   [](std::byte b) { return std::to_integer<char>(b); });
            return createSource(e.workspace->info().root, request.targetRelativePath, text);
        })
        .transform([&](const SourceAsset& asset) {
            e.workspace->refresh();
            e.shell->tell(e.shell->say("Imported: ", "已导入：") + asset.relativePath, Tone::Good);
            return agent_mcp::AssetImportResult{.guid = asset.guid,
                                                .relativePath = asset.relativePath,
                                                .cookMessage =
                                                    "the editor cooks it in the background"};
        });
}

[[nodiscard]] Result<std::string> save(void* context) {
    Editor& e = *static_cast<Editor*>(context);
    if (!e.file) {
        return makeError(ErrorCode::InvalidArgument, "no scene is open in the editor");
    }
    if (e.file->changedOutside()) {
        return makeError(ErrorCode::InvalidArgument,
                         "another program has changed the file; the user has to save it");
    }
    return e.file->save().transform([&] {
        saved(e);
        e.shell->tell(e.shell->say("Saved", "已保存"), Tone::Good);
        return e.file->path().generic_string();
    });
}

/// Shows who is there, and tells the user of one that asks.
void showAgents(Editor& e) {
    std::vector<AgentsPanel::Agent> shown;
    for (const agent_mcp::ClientSummary& client : e.agents->server.clients()) {
        const AgentAccess access = accessOf(client);
        shown.push_back({.id = client.id,
                         .name = client.name,
                         .access = access,
                         .waiting = client.pendingMessages});
        // Its first message has its name.
        if (access == AgentAccess::Asked && client.pendingMessages > 0 &&
            e.agents->announced.insert(client.id).second) {
            e.shell->tell(std::format("{} {}", client.name,
                                      e.shell->say("wants to join the editor", "请求接入编辑器")),
                          Tone::Warning);
            e.shell->openPanel("agents");
        }
    }
    e.shell->agents().setAgents(std::move(shown));
}

} // namespace

void openAgents(Editor& e) {
    const std::filesystem::path& root = e.workspace->info().root;
    auto server =
        agent_mcp::LocalMcpServer::bind(endpointOf(e.user, root),
                                        {.device = e.device.get(),
                                         .renderer = e.renderer.get(),
                                         .world = &e.world,
                                         .assets = &e.assets,
                                         .builder = &e.builder,
                                         .editHook = {.context = &e, .onSceneChanged = take},
                                         .assetImportHook = {.context = &e, .importAsset = import},
                                         .saveHook = {.context = &e, .save = save},
                                         .editing = true},
                                        policyOf(e, AgentAccess::Look));
    if (!server) {
        logWarn("editor: no agents can join: {}", server.error().message);
        return;
    }
    e.agents = std::make_unique<Agents>(Agents{.server = std::move(*server)});
    if (const auto directory = platform::executableDirectory()) {
        e.shell->agents().setCommand(std::format(R"("{}" --agent --project "{}")",
                                                 (*directory / "kagami_editor").string(),
                                                 root.string()));
    }
}

void closeAgents(Editor& e) {
    e.agents.reset();
    e.shell->agents().setAgents({});
    e.shell->agents().setCommand({});
}

bool interruptAgents(Editor& e) {
    if (!e.agents || !e.agents->server.abortTransaction()) {
        return false;
    }
    e.shell->reload();
    e.redraw.sceneChanged();
    e.shell->tell(
        e.shell->say("The unfinished edit of an agent was undone", "已撤销 agent 尚未完成的编辑"),
        Tone::Info);
    return true;
}

void followAgents(Editor& e) {
    if (!e.agents || !e.pipelinesReady) { // A picture would wait for them.
        return;
    }
    const std::uint64_t frame = e.device->frameIndex();
    const bool open = e.world.transactionOpen();
    const bool busy = e.shell->viewport().dragging() || e.shell->tree().captured().isValid();
    const std::size_t handled = e.agents->server.pump(busy);
    if (std::exchange(e.agents->edited, false)) {
        followed(e, {});
        e.shell->reload();
    } else if (open != e.world.transactionOpen() || (open && handled > 0)) {
        // The user sees what an agent has not finished yet.
        e.redraw.sceneChanged();
        e.shell->reload();
    }
    if (e.device->frameIndex() != frame) { // It took pictures with a camera of its own.
        e.builder.invalidateHistory();
        e.redraw.sceneChanged();
    }
    showAgents(e);
}

void perform(Editor& e, const AgentAction& action) {
    if (!e.agents) {
        return;
    }
    const bool open = e.world.transactionOpen();
    const auto showUndone = [&] {
        if (open && !e.world.transactionOpen()) { // It was that of this agent.
            e.shell->reload();
            e.redraw.sceneChanged();
        }
    };
    if (!action.access) {
        e.agents->server.disconnectClient(action.agent);
        showUndone();
        return;
    }
    const auto approval =
        *action.access == AgentAccess::Refused ? ClientApproval::Denied : ClientApproval::Approved;
    if (const auto done =
            e.agents->server.setApproval(action.agent, approval, policyOf(e, *action.access));
        !done) {
        refuse(e, done.error()); // It has left.
    }
    showUndone();
}

Result<void> joinEditor(const Options& options) {
    const auto user = platform::userDirectories("dev.kagami.editor", options.userDirectory);
    if (!user) {
        return std::unexpected(user.error());
    }
    const auto info = openProject(firstProject(options));
    if (!info) {
        return std::unexpected(info.error());
    }
    auto editor = platform::LocalClient::connect(endpointOf(*user, info->root));
    if (!editor) {
        return makeError(
            ErrorCode::NotFound,
            std::format("no editor has {} open ({})", info->root.string(), editor.error().message));
    }
    agent_mcp::StdioTransport transport(agent_mcp::Policy{}.maxMessageBytes);
    // An answer may still come after the last question of a script.
    constexpr std::chrono::seconds kLastAnswers{2};
    auto heard = std::chrono::steady_clock::now();
    while (!transport.closed() || std::chrono::steady_clock::now() - heard < kLastAnswers) {
        for (const std::string& line : transport.poll()) {
            if (auto sent = editor->send(line); !sent) {
                return sent;
            }
            heard = std::chrono::steady_clock::now();
        }
        constexpr std::uint32_t kWait = 10; // Milliseconds.
        const auto answer = editor->readLine(kWait);
        if (!answer) {
            return std::unexpected(answer.error());
        }
        if (*answer) {
            agent_mcp::StdioTransport::send(**answer);
            heard = std::chrono::steady_clock::now();
        }
    }
    return {};
}

} // namespace kagami::editor
