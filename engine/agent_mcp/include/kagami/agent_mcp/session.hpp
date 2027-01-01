// SPDX-License-Identifier: Apache-2.0
#pragma once

// MCP session (Charter §21, docs/mcp.md): JSON-RPC 2.0 messages in, responses out. The host
// calls handle() only at frame boundaries, so every scene edit lands between two frames.
// Captures and picks render their own offscreen frames synchronously, which also keeps
// simulation ticks paused while they accumulate. Tools are capability-scoped and every
// transaction is bounded in size and time (Charter §21.3).

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/ui_runtime.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::agent_mcp {

struct Tool;

/// What a tool may do. A session lists and accepts only the tools its Policy allows.
enum class Capability : std::uint8_t {
    Perception, ///< Read-only: describe, queries, captures, picks.
    SceneEdit,  ///< Scene mutations and transactions.
    AssetWrite, ///< Writes files (scene_save) under the project root or /tmp/kagami-*.
};

struct Policy {
    bool perception = true;
    bool sceneEdit = true;
    bool assetWrite = false;
    /// Commands in one transaction (an edit outside a transaction is one command).
    std::size_t maxTransactionCommands = 256;
    /// Wall time from txn_begin after which edits and the commit are refused.
    std::chrono::seconds maxTransactionTime{300};
    /// Bytes of one JSON-RPC message.
    std::size_t maxMessageBytes = std::size_t{64} * 1024;
    /// Root for AssetWrite paths (relative paths resolve against it); empty allows only
    /// /tmp/kagami-*.
    std::filesystem::path projectRoot;

    [[nodiscard]] bool allows(Capability capability) const noexcept {
        switch (capability) {
        case Capability::Perception:
            return perception;
        case Capability::SceneEdit:
            return sceneEdit;
        case Capability::AssetWrite:
            return assetWrite;
        }
        return false;
    }
};

/// Host hook invoked atomically when an MCP single edit or transaction commits. Returning an
/// error rolls back the edit in `World` and reports the failure to the MCP client.
struct EditHook {
    void* context = nullptr;
    Result<void> (*onSceneChanged)(void* context, std::string_view author,
                                   std::string_view toolName, const runtime::Registry& before,
                                   const runtime::Registry& after) = nullptr;
};

struct AssetImportRequest {
    std::filesystem::path source;
    std::string targetRelativePath;
    bool cook = true;
};

struct AssetImportResult {
    Guid guid;
    std::string relativePath;
    bool cooked = false;
    std::string cookMessage;
};

/// Host hook for the `asset_import` tool (RFC 0006 §3.5, #475). Kept as a callback so
/// `engine/agent_mcp` never links `tools/cooker`.
struct AssetImportHook {
    void* context = nullptr;
    Result<AssetImportResult> (*importAsset)(void* context,
                                             const AssetImportRequest& request) = nullptr;
};

/// Host hook in place of the scene file that `scene_save` writes: saves the document that the world
/// follows, and returns its path.
struct SaveHook {
    void* context = nullptr;
    Result<std::string> (*save)(void* context) = nullptr;
};

struct SessionTargets {
    rhi::Device* device = nullptr;
    renderer::Renderer* renderer = nullptr;
    runtime::World* world = nullptr;
    runtime::AssetLibrary* assets = nullptr;
    runtime::FrameBuilder* builder = nullptr;
    runtime::UiRuntime* ui = nullptr;       ///< The live UI document, if the host has one.
    runtime::ActionMapper* input = nullptr; ///< Required with `ui`: the mapper it was loaded for.
    const runtime::AudioPlayer* audio = nullptr; ///< If the host plays sound.
    EditHook editHook{};
    AssetImportHook assetImportHook{};
    SaveHook saveHook{};
    /// `world` is the scene that an editor shows: it never ticks, its document keeps the history,
    /// and the tools that need a running game are absent.
    bool editing = false;
    std::string clientName;
};

struct ToolOutput {
    std::string json; ///< Structured result (also sent as the text content).
    struct Image {
        std::string mimeType;
        std::string base64;
    };
    std::vector<Image> images;
    bool isError = false;
};

class Session {
public:
    Session(SessionTargets targets, Policy policy);

    /// Handles one JSON-RPC 2.0 message; returns the response line, or nothing for a
    /// notification.
    [[nodiscard]] std::optional<std::string> handle(std::string_view message);
    /// Runs one tool directly (tests and the host's scripted runs), with the same capability,
    /// input and budget checks as tools/call.
    [[nodiscard]] ToolOutput callTool(std::string_view name, std::string_view argumentsJson);
    /// The tools/list array this session's policy allows, as JSON.
    [[nodiscard]] std::string toolsJson() const;

    /// Rolls back the open transaction of this session for the host, for example because the user
    /// edits the scene. Edits are then refused until the client commits, rolls back or begins.
    void abortTransaction();

    [[nodiscard]] const Policy& policy() const noexcept { return policy_; }
    void setPolicy(Policy policy) { policy_ = std::move(policy); }
    void setClientName(std::string name) { targets_.clientName = std::move(name); }

    /// Renders one offscreen frame of the session view at the capture extent.
    [[nodiscard]] Result<renderer::FrameReadback> renderView(renderer::Readback readbacks,
                                                             std::array<std::uint32_t, 2> pickPixel,
                                                             renderer::Accumulation accumulation,
                                                             bool forceReset);
    [[nodiscard]] platform::Extent extent() const noexcept { return extent_; }
    /// Sets the offscreen view extent (captures may change it again).
    void setExtent(platform::Extent extent) noexcept { extent_ = extent; }
    /// Upscaling of the Temporal frames renderView() draws without internal-resolution readbacks
    /// (Motion, Visibility, Depth); every other frame renders at the view extent.
    void setUpscaling(const renderer::Upscaling& upscaling) noexcept { upscaling_ = upscaling; }
    /// Gives a frame the sampling rates, transport paths and upscaling of the session, as
    /// render_settings may have changed them.
    void applyGraphics(renderer::FrameDesc& frame) const noexcept;
    /// FrameDesc::giBlock of the frames renderView() draws.
    void setGiBlock(std::uint32_t side) noexcept { giBlock_ = side; }
    /// Bloom, lens-flare, glare and vignette intensities of the frames renderView() draws
    /// (docs/rendering.md §11).
    void setPost(float bloom, float flare, float glare, float vignette) noexcept {
        bloom_ = bloom;
        flare_ = flare;
        glare_ = glare;
        vignette_ = vignette;
    }
    /// Quality-tier transport paths of the frames renderView() draws: ray-traced subsurface
    /// scattering (docs/rendering.md §14) and Ultra rough transmission and dispersion (§9.2).
    void setTransport(bool subsurface, bool ultraTransmission) noexcept {
        subsurface_ = subsurface;
        ultraTransmission_ = ultraTransmission;
    }
    /// DRT look of the frames renderView() draws (SDR, docs/rendering.md §10.3).
    void setLook(renderer::DrtLook look) noexcept { look_ = look; }
    /// Overrides both full cameras for temporal sequence playback without editing the world.
    void setViewCameras(const renderer::CameraDesc& current,
                        const renderer::CameraDesc& previous) noexcept {
        viewCameras_ = std::array{current, previous};
    }

    /// The Sun light of the frames renderView() draws (runtime::Light).
    struct ViewSun {
        Quat rotation;
        float intensity = 0.0F;
        std::array<float, 3> color{1.0F, 1.0F, 1.0F};
        float angularRadius = 0.0F;
    };
    /// Replaces the world's Sun light without editing the world (nullopt: the world's). A view of
    /// a world without one then fails.
    void setViewSun(const std::optional<ViewSun>& sun) noexcept { viewSun_ = sun; }

    /// A camera position and rotation for the frames renderView() draws.
    struct ViewPose {
        Vec3d position;
        Quat rotation;
    };
    /// Moves the view of the frames renderView() draws without editing the world: `current` and
    /// `previous` replace the scene camera's pose for the frame and for its motion vectors
    /// (nullopt: the scene camera's). A world edit (SetCamera) would restart every renderer
    /// history instead.
    void setViewPose(std::optional<ViewPose> current, std::optional<ViewPose> previous) noexcept {
        viewCameras_.reset();
        pose_ = current;
        previousPose_ = previous;
    }

private:
    struct ToolCall;

    /// If the policy grants the tool, and the host has what it needs.
    [[nodiscard]] Result<void> offers(const Tool& tool) const;

    // Scene (tools_scene.cpp).
    [[nodiscard]] ToolOutput describe() const;
    [[nodiscard]] ToolOutput getEntity(const ToolCall& call) const;
    [[nodiscard]] ToolOutput transaction(std::string_view name);
    [[nodiscard]] ToolOutput spawn(const ToolCall& call);
    [[nodiscard]] ToolOutput loadScript(const ToolCall& call);
    [[nodiscard]] ToolOutput scriptErrors() const;
    [[nodiscard]] ToolOutput spawnPrefab(const ToolCall& call);
    [[nodiscard]] ToolOutput loadLevel(const ToolCall& call);
    [[nodiscard]] ToolOutput animate(const ToolCall& call);
    [[nodiscard]] ToolOutput playMusic(const ToolCall& call);
    [[nodiscard]] ToolOutput sendMessage(const ToolCall& call);
    [[nodiscard]] ToolOutput step(const ToolCall& call) const;
    [[nodiscard]] ToolOutput remove(const ToolCall& call);
    [[nodiscard]] ToolOutput setStruct(std::string_view structName, const ToolCall& call);
    [[nodiscard]] ToolOutput lookAt(const ToolCall& call);
    [[nodiscard]] ToolOutput saveScene(const ToolCall& call) const;
    // Assets (tools_asset.cpp).
    [[nodiscard]] ToolOutput importAsset(const ToolCall& call);
    // Layout (tools_layout.cpp).
    [[nodiscard]] ToolOutput place(runtime::Entity entity,
                                   const Result<runtime::Transform>& placed);
    [[nodiscard]] ToolOutput placeOn(const ToolCall& call);
    [[nodiscard]] ToolOutput placeNextTo(const ToolCall& call);
    [[nodiscard]] ToolOutput placeRow(const ToolCall& call);
    // Geometric queries and contacts (tools_physics.cpp).
    [[nodiscard]] ToolOutput raycast(const ToolCall& call) const;
    [[nodiscard]] ToolOutput sweep(const ToolCall& call) const;
    [[nodiscard]] ToolOutput overlap(const ToolCall& call) const;
    [[nodiscard]] ToolOutput findPath(const ToolCall& call) const;
    [[nodiscard]] ToolOutput contacts(const ToolCall& call) const;
    [[nodiscard]] ToolOutput audioVoices() const; // tools_audio.cpp
    // UI (tools_ui.cpp).
    [[nodiscard]] ToolOutput describeUi() const;
    [[nodiscard]] ToolOutput activateUi(const ToolCall& call) const;
    // View (tools_view.cpp).
    [[nodiscard]] ToolOutput renderSettings(const ToolCall& call);
    [[nodiscard]] ToolOutput capture(const ToolCall& call);
    [[nodiscard]] ToolOutput pick(const ToolCall& call);
    [[nodiscard]] Result<void> resize(const ToolCall& call);

    /// Applies `command` within the transaction budget (session.cpp).
    [[nodiscard]] Result<runtime::CommandResult> apply(const runtime::Command& command);
    /// Commits the open transaction after running `editHook.onSceneChanged` (rolling back if the
    /// hook fails).
    [[nodiscard]] Result<void> commitWithHook(std::string_view toolName);
    [[nodiscard]] std::string_view editAuthor() const noexcept;

    SessionTargets targets_;
    Policy policy_;
    platform::Extent extent_{960, 540};
    renderer::Upscaling upscaling_ = renderer::NoUpscale{};
    float frameRate_ = 60.0F; ///< What a dynamic render scale holds.
    std::uint32_t giBlock_ = renderer::qualityGiBlock(renderer::QualityTier::High);
    float bloom_ = 0.0F;
    float flare_ = 0.0F;
    float glare_ = 0.0F;
    float vignette_ = 0.0F;
    bool subsurface_ = true;
    bool ultraTransmission_ = false;
    renderer::DrtLook look_ = renderer::DrtLook::Aces;
    std::optional<std::array<renderer::CameraDesc, 2>> viewCameras_;
    std::optional<ViewSun> viewSun_;
    std::optional<ViewPose> pose_;
    std::optional<ViewPose> previousPose_;
    std::size_t transactionCommands_ = 0;
    bool transactionAborted_ = false;
    std::chrono::steady_clock::time_point transactionStart_;
    std::optional<runtime::Registry> transactionBefore_;
    std::string_view activeToolName_;
};

} // namespace kagami::agent_mcp
