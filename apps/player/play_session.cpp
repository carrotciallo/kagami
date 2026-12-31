// SPDX-License-Identifier: Apache-2.0
#include "play_session.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <format>
#include <utility>
#include <variant>

namespace kagami::player {
namespace {

[[nodiscard]] Result<Guid> assetNamed(const runtime::AssetLibrary& assets, std::string_view name) {
    const auto* entry = assets.manifest().findByName(name);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, std::format("the assets have no \"{}\"", name));
    }
    return entry->guid;
}

[[nodiscard]] std::string textOf(std::span<const std::byte> bytes) {
    std::string text(bytes.size(), '\0');
    std::ranges::transform(bytes, text.begin(),
                           [](std::byte byte) { return std::to_integer<char>(byte); });
    return text;
}

[[nodiscard]] Result<std::string> readUiDoc(const runtime::AssetLibrary& assets,
                                            std::string_view name) {
    return assetNamed(assets, name)
        .and_then([&](const Guid& guid) {
            return assets.read(guid, runtime::cooked::AssetType::UiDocument);
        })
        .transform([](const std::vector<std::byte>& bytes) { return textOf(bytes); });
}

[[nodiscard]] std::string_view startSceneName(const exporter::GameDescription& game) {
    if (!game.start.empty()) {
        return game.start;
    }
    return game.roots.empty() ? std::string_view{} : std::string_view(game.roots.front());
}

} // namespace

PlaySession::PlaySession(exporter::GameDescription game, runtime::World world,
                         runtime::ActionMap actions, render_2d::QuadBatcher* quads,
                         runtime::AudioPlayer* audio)
    : game_(std::move(game)), world_(std::move(world)), mapper_(std::move(actions)), quads_(quads),
      audio_(audio) {}

Result<void> PlaySession::loadUi(const runtime::AssetLibrary& assets, const runtime::UiFonts& fonts,
                                 std::optional<Menu::Desc> menuDesc) {
    if (!game_.hud.empty()) {
        auto hud = readUiDoc(assets, game_.hud).and_then([&](const std::string& json) {
            return runtime::UiRuntime::load(json, fonts, mapper_.map());
        });
        if (!hud) {
            return std::unexpected(hud.error());
        }
        hud_ = std::move(*hud);
        hud_->setApp({.read = [this](std::string_view key) -> runtime::UiValue {
                          return key == "hint" ? runtime::UiValue(controlsHint(*hud_, mapper_))
                                               : runtime::UiValue{};
                      },
                      .write = {},
                      .call = {}});
        if (quads_ != nullptr) {
            hud_->loadImages(assets, *quads_);
        }
    }
    if (menuDesc && !game_.menu.empty()) {
        if (menuDesc->document.empty()) {
            auto doc = readUiDoc(assets, game_.menu);
            if (!doc) {
                return std::unexpected(doc.error());
            }
            menuDesc->document = std::move(*doc);
        }
        auto menu = Menu::create(std::move(*menuDesc), fonts, mapper_);
        if (!menu) {
            return std::unexpected(menu.error());
        }
        menu_ = std::move(*menu);
        if (quads_ != nullptr) {
            menu_->ui().loadImages(assets, *quads_);
        }
        if (hud_) {
            hud_->setLocale(menu_->locale());
        }
    }
    return {};
}

Result<std::unique_ptr<PlaySession>> PlaySession::fromRegistry(RegistryBoot boot) {
    auto actions = buildActionMap(boot.game);
    if (!actions) {
        return std::unexpected(actions.error());
    }
    auto world = runtime::World::create(std::move(boot.scene), boot.jobs, boot.library);
    if (!world) {
        return std::unexpected(world.error());
    }
    world->setJournaling(boot.enableJournaling);
    std::unique_ptr<PlaySession> session(new PlaySession(
        std::move(boot.game), std::move(*world), std::move(*actions), boot.quads, boot.audio));
    session->setPaused(boot.paused);
    if (boot.assets != nullptr && boot.fonts != nullptr) {
        if (auto ui = session->loadUi(*boot.assets, *boot.fonts, std::nullopt); !ui) {
            return std::unexpected(ui.error());
        }
    }
    return session;
}

Result<std::unique_ptr<PlaySession>> PlaySession::fromAssets(AssetBoot boot) {
    if (boot.assets == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "PlaySession::fromAssets requires assets");
    }
    auto actions = buildActionMap(boot.game);
    if (!actions) {
        return std::unexpected(actions.error());
    }
    const std::string_view start = startSceneName(boot.game);
    if (start.empty()) {
        return makeError(ErrorCode::InvalidArgument, "game description has no start scene");
    }
    const auto startGuid = assetNamed(*boot.assets, start);
    if (!startGuid) {
        return std::unexpected(startGuid.error());
    }
    auto world = runtime::World::create(runtime::Registry{}, boot.jobs, boot.library);
    if (!world) {
        return std::unexpected(world.error());
    }
    world->setJournaling(boot.enableJournaling);
    std::unique_ptr<PlaySession> session(new PlaySession(
        std::move(boot.game), std::move(*world), std::move(*actions), boot.quads, boot.audio));
    session->setPaused(boot.paused);
    if (boot.fonts != nullptr) {
        if (auto ui = session->loadUi(*boot.assets, *boot.fonts, std::move(boot.menu)); !ui) {
            return std::unexpected(ui.error());
        }
    }
    const runtime::LoadLevel first{.scene = *startGuid, .keep = {}};
    if (boot.loadStartImmediately) {
        if (auto loaded = session->world_.apply(first); !loaded) {
            return std::unexpected(loaded.error());
        }
    } else {
        session->levels_.request(first);
    }
    return session;
}

void PlaySession::setPaused(bool paused) noexcept {
    paused_ = paused;
    world_.setPaused(paused_ || physicsStop_.stopped() || (menu_ && menu_->open()));
}

void PlaySession::applyInput(std::uint64_t tickEndNs) {
    Result<void> applied;
    if (track_) {
        const runtime::ActionState state = track_->at(trackTick_++);
        if (state != world_.actions()) {
            applied = world_.apply(runtime::SetActionState{state})
                          .transform([](const runtime::CommandResult&) {});
        }
    } else if (hud_) {
        applied = hud_->applyInput(world_, mapper_, tickEndNs);
    } else {
        const runtime::ActionState state = mapper_.sample(tickEndNs);
        if (state != world_.actions()) {
            applied = world_.apply(runtime::SetActionState{state})
                          .transform([](const runtime::CommandResult&) {});
        }
    }
    if (!applied) {
        logWarn("input: {}", applied.error().message);
    }
}

Result<void> PlaySession::stepTick(const runtime::ActionState& state) {
    if (state != world_.actions()) {
        if (auto applied = world_.apply(runtime::SetActionState{state}); !applied) {
            return std::unexpected(applied.error());
        }
    }
    return app::tickChecked(world_);
}

Result<void> PlaySession::stepOne() {
    if (track_) {
        return stepTick(track_->at(trackTick_++));
    }
    return stepTick(mapper_.sample(platform::monotonicNanoseconds()));
}

bool PlaySession::advance(std::uint64_t nowNs, std::uint64_t elapsedNs) {
    if (levels_.progress()) {
        return false;
    }
    const bool menuOpen = menu_ && menu_->open();
    const bool effectivePause = paused_ || menuOpen;
    if (physicsStop_.advance(world_, effectivePause, elapsedNs,
                             [this, nowNs](std::uint64_t lag) { applyInput(nowNs - lag); })) {
        (void)world_.takeLevelRequest();
        return true;
    }
    if (!effectivePause && !physicsStop_.stopped()) {
        playSeconds_ += static_cast<double>(elapsedNs) * 1e-9;
    }
    return false;
}

void PlaySession::pushEvent(const platform::WindowEvent& event, bool loading) {
    route(event, loading);
}

void PlaySession::pushEvent(const platform::GamepadEvent& event, bool loading) {
    route(event, loading);
}

template <typename Event>
void PlaySession::route(const Event& event, bool loading) {
    if (loading ? !keepWhileLoading(event) : menu_ && menu_->push(event)) {
        return;
    }
    if (hud_) {
        hud_->push(mapper_, event);
    } else {
        mapper_.push(event);
    }
}

bool PlaySession::updateLevel(runtime::AssetLibrary& assets, renderer::Renderer& renderer,
                              runtime::FrameBuilder& builder, double budgetSeconds) {
    return levels_.update({.world = world_,
                           .assets = assets,
                           .renderer = renderer,
                           .builder = builder,
                           .player = audio_},
                          budgetSeconds);
}

Result<renderer::FrameDesc> PlaySession::buildFrame(runtime::FrameBuilder& builder,
                                                    runtime::AssetLibrary& assets,
                                                    renderer::Renderer& renderer,
                                                    std::uint64_t sinceLastFrameNs) {
    auto frame = builder.build(world_, assets, renderer);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    frame->bloom = game_.bloom;
    frame->vignette = game_.vignette;
    frame->deltaSeconds = static_cast<float>(static_cast<double>(sinceLastFrameNs) * 1e-9);
    if (audio_ != nullptr) {
        audio_->update(world_, assets, {frame->camera.position, frame->camera.rotation},
                       sinceLastFrameNs, &renderer.acoustics());
        frame->acousticSources = audio_->acousticSources();
    }
    return frame;
}

std::optional<renderer::OverlayRecorder> PlaySession::buildUi(platform::Extent extent,
                                                              double scale) {
    const bool menuOpen = menu_ && menu_->open();
    if (quads_ == nullptr || (!menuOpen && !hud_)) {
        return std::nullopt;
    }
    const auto synced = menuOpen ? menu_->sync(world_) : hud_->syncBindings(world_);
    if (!synced) {
        if (synced.error().message != lastBindingError_) {
            lastBindingError_ = synced.error().message;
            logWarn("ui: {}", lastBindingError_);
        }
    } else {
        lastBindingError_.clear();
    }
    runtime::UiRuntime& active = menuOpen ? menu_->ui() : *hud_;
    active.layout({.width = extent.width, .height = extent.height, .scale = scale});
    quads_->clear();
    active.tree().draw(*quads_);
    return renderer::OverlayRecorder{
        .record =
            [](void* context, rg::RenderGraph& graph, rg::TextureId target, platform::Extent size) {
                return static_cast<render_2d::QuadBatcher*>(context)->record(graph, target, size);
            },
        .context = quads_};
}

std::vector<runtime::ScriptError> PlaySession::takeNewScriptErrors() {
    // The world keeps the most recent ones only, so their number says nothing.
    const std::uint64_t since = std::exchange(errorsSince_, world_.tickIndex());
    std::vector<runtime::ScriptError> fresh;
    std::ranges::copy_if(world_.scriptErrors(), std::back_inserter(fresh),
                         [since](const runtime::ScriptError& e) { return e.tick >= since; });
    return fresh;
}

Result<std::size_t> PlaySession::reloadScripts() {
    std::size_t changed = 0;
    runtime::SimulationLibrary* library = world_.library();
    if (library == nullptr) {
        return changed;
    }
    const std::vector<runtime::ScriptSource> loaded = world_.scripts();
    for (const runtime::ScriptSource& script : loaded) {
        const std::optional<Guid> asset = parseGuid(script.name);
        if (!asset) {
            continue; // Not of an asset.
        }
        const auto source = library->script(*asset);
        if (!source) {
            return std::unexpected(source.error());
        }
        if (**source == script.source) {
            continue;
        }
        const auto set = world_.apply(runtime::SetScript{.name = script.name, .source = **source});
        if (!set) {
            return std::unexpected(set.error());
        }
        ++changed;
    }
    return changed;
}

Result<EntitySnapshot> PlaySession::extractEntitySnapshot(runtime::Entity entity) const {
    const runtime::Registry& registry = world_.registry();
    if (!registry.alive(entity)) {
        return makeError(ErrorCode::NotFound, "entity is not alive in the play world");
    }
    EntitySnapshot snapshot{.entity = entity, .components = {}};
    for (std::uint32_t id = 0; id < runtime::kComponentCount; ++id) {
        if (runtime::derivedComponent(id)) {
            continue;
        }
        const void* data = registry.component(entity, id);
        if (data == nullptr) {
            continue;
        }
        const std::size_t size = runtime::kComponents.at(id).info->size;
        std::vector<std::byte> bytes(size);
        if (size > 0) {
            std::memcpy(bytes.data(), data, size);
        }
        snapshot.components.push_back(
            runtime::ComponentEdit{.entity = entity, .component = id, .value = std::move(bytes)});
    }
    return snapshot;
}

void PlaySession::setLocale(std::string_view locale) {
    if (hud_) {
        hud_->setLocale(locale);
    }
    if (menu_) {
        menu_->ui().setLocale(locale);
    }
}

void lightOnGrid(renderer::FrameDesc& frame, renderer::QualityTier quality,
                 std::uint32_t lightingRows, std::uint32_t height) {
    const auto* taau = std::get_if<renderer::Taau>(&frame.upscaling);
    if (taau != nullptr && taau->upscaler == renderer::Upscaler::Oidn) {
        frame.giRate = renderer::GiRate::Full; // The network needs noise that no two pixels share.
        return;
    }
    if (lightingRows == 0) {
        return;
    }
    const bool ultra = quality == renderer::QualityTier::Ultra;
    const float scale = taau != nullptr ? taau->renderScale : 1.0F;
    const float rows = static_cast<float>(height) * scale;
    const float lit = static_cast<float>(lightingRows) * (ultra ? 2.0F : 1.0F);
    frame.lightingDivisor =
        static_cast<std::uint32_t>(std::clamp(std::round(rows / lit), 1.0F, 4.0F));
    if (frame.lightingDivisor > 1) {
        frame.giRate = ultra ? renderer::GiRate::Checkerboard : renderer::GiRate::Quarter;
    }
}

} // namespace kagami::player
