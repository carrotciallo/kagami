// SPDX-License-Identifier: Apache-2.0
// The picture: the scene, the lines over it and the panels, drawn when something changes.
#include "editor.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/settings.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace kagami::editor {
namespace {

constexpr auto kIdleWait = std::chrono::milliseconds(4);
constexpr std::uint64_t kSecond = 1'000'000'000;
/// Between the frames of a window without the focus.
constexpr std::uint64_t kBackgroundInterval = kSecond / 15;
/// The scene stays coarse for this long after its size changed, as it does with each step of a
/// drag.
constexpr std::uint64_t kCoarseTime = kSecond / 5;
/// A smaller scene is not drawn.
constexpr std::uint32_t kLeastPixels = 16;

[[nodiscard]] renderer::DebugView debugViewOf(ViewSettings::Look look) {
    switch (look) {
    case ViewSettings::Look::Lit:
        return renderer::DebugView::Lit;
    case ViewSettings::Look::Solid:
        return renderer::DebugView::Solid;
    case ViewSettings::Look::SolidEntity:
        return renderer::DebugView::SolidEntity;
    case ViewSettings::Look::FalseColor:
        return renderer::DebugView::FalseColor;
    }
    std::unreachable();
}

/// Tells `redraw` what changed about how the scene is seen.
void followView(Editor& e, std::uint64_t now) {
    if (e.shell->takeCameraReset()) {
        e.fly.reset();
    }
    const bool moved = e.fly.update(shownWorld(e).camera(), now);
    const float exposure = e.shell->exposureOffset();
    const bool exposed = std::exchange(e.exposure, exposure) != exposure;
    const auto look = e.shell->viewport().settings().look;
    if (std::exchange(e.look, look) != look || exposed) {
        e.redraw.sceneRefined(); // The reference has no exposure.
    }
    if (moved) {
        e.redraw.sceneChanged();
    }
}

/// Makes the reference, and shows it beside the image of the engine.
void followComparison(Editor& e) {
    const ViewSettings& view = e.shell->viewport().settings();
    const bool lit =
        view.look == ViewSettings::Look::Lit || view.look == ViewSettings::Look::FalseColor;
    const bool compare = view.compare && lit && !e.play && e.file;
    e.redraw.setCompare(compare);
    if (std::exchange(e.split, view.split) != view.split && compare) {
        e.redraw.sceneNeeded();
    }
    e.shell->showReference(e.redraw.reference());
}

/// The pixel whose light the meter has to show, once the scene stands still.
[[nodiscard]] std::optional<std::array<std::uint32_t, 2>> meteredPixel(const Editor& e) {
    const auto pixel = e.shell->viewport().pixel();
    const auto look = e.shell->viewport().settings().look;
    const bool lit = look == ViewSettings::Look::Lit || look == ViewSettings::Look::FalseColor;
    return lit && !playing(e) && !e.shell->overPanel() ? pixel : std::nullopt;
}

/// The navigation mesh, and the contacts of the last tick of the game.
[[nodiscard]] std::vector<WorldLine> worldLines(Editor& e) {
    constexpr std::uint32_t kMesh = 0x3FA9F5C0U;
    constexpr std::uint32_t kContact = 0xFFB020FFU;
    constexpr float kNormal = 0.25F; // Meters.
    const ViewSettings& settings = e.shell->viewport().settings();
    const runtime::World& world = shownWorld(e);
    std::vector<WorldLine> lines;
    if (settings.navigation) {
        for (const std::array<Vec3d, 2>& edge : world.navigationEdges()) {
            lines.push_back({.a = edge[0], .b = edge[1], .color = kMesh});
        }
    }
    if (settings.colliders && e.play) {
        for (const physics::ContactEvent& contact : world.contacts()) {
            if (contact.phase != physics::ContactPhase::Exit) {
                const Vec3 along = contact.normal * kNormal;
                lines.push_back({.a = contact.point,
                                 .b = contact.point + Vec3d{along.x, along.y, along.z},
                                 .color = kContact});
            }
        }
    }
    return lines;
}

/// Brings the panels up to `now`, and draws them and the lines of the viewport if they changed.
/// Returns where the scene goes.
[[nodiscard]] renderer::TargetRect updatePanels(Editor& e, platform::Extent window,
                                                std::uint64_t now) {
    // A transition does not jump over a frame that took long.
    constexpr float kLongest = 1.0F / 30.0F;
    const auto seconds =
        static_cast<float>(static_cast<double>(now - std::exchange(e.lastUpdate, now)) * 1e-9);
    const double scale = e.window->contentScale();
    const bool painted =
        e.shell->layout({window.width, window.height, scale}, std::min(seconds, kLongest));
    const renderer::TargetRect scene = e.shell->sceneRect();
    Viewport& viewport = e.shell->viewport();
    const bool seen =
        viewport.setFrame({.rect = scene,
                           .scale = scale,
                           .camera = e.play && playing(e) ? e.play->camera : e.fly.view()}) &&
        e.file;
    // The lines follow what the game moves.
    const ViewSettings& settings = viewport.settings();
    const bool moving =
        playing(e) && (settings.navigation || settings.colliders || !e.shell->selection().empty());
    if (painted || seen || moving) {
        viewport.setRunning(playing(e));
        viewport.setWorldLines(worldLines(e));
        e.ui->draw(e.shell->tree(), [&](render_2d::QuadBatcher& batch) {
            if (e.file) {
                viewport.draw(batch, e.shell->selection());
            }
        });
        e.redraw.overlayChanged();
    }
    e.shell->tree().sync(*e.window);

    const bool first = e.lastDrawn == 0;
    if (e.redraw.resize(scene.extent) && !first) {
        e.resized = now;
    } else if (e.resized && now - *e.resized > kCoarseTime) {
        e.resized.reset();
        e.redraw.sceneChanged();
    }
    return scene;
}

/// Draws the panels, over the interface of the game in the place of the scene. `context`: Editor.
[[nodiscard]] Result<rg::TextureId> recordInterfaces(void* context, rg::RenderGraph& graph,
                                                     rg::TextureId target,
                                                     platform::Extent extent) {
    Editor& e = *static_cast<Editor*>(context);
    render_2d::QuadBatcher* game = nullptr;
    if (e.play && e.play->interface) {
        game = e.play->ui.quads.get();
    } else if (e.uiPreview && e.uiPreview->ui) {
        game = e.uiPreview->with.quads.get();
    }
    if (game == nullptr) {
        return e.ui->quads().record(graph, target, extent);
    }
    const renderer::TargetRect scene = e.shell->sceneRect();
    return game
        ->record(graph, target, extent,
                 {.x = static_cast<float>(scene.x),
                  .y = static_cast<float>(scene.y),
                  .clip = scene.extent})
        .and_then([&](rg::TextureId drawn) {
            return e.ui->quads().record(graph, drawn, extent, {.over = drawn != target});
        });
}

[[nodiscard]] Result<rg::TextureId> recordPanelArea(void* context, rg::RenderGraph& graph,
                                                    rg::TextureId target, platform::Extent extent,
                                                    rhi::RenderingArea area) {
    auto& e = *static_cast<Editor*>(context);
    return e.ui->quads().record(graph, target, extent, {.area = area});
}

[[nodiscard]] Result<void> renderScene(Editor& e, renderer::FrameTarget& target,
                                       std::uint64_t now) {
    auto frame = e.play ? buildPlayFrame(e, now - e.lastDrawn)
                        : e.builder.build(e.world, e.assets, *e.renderer);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    if (!playing(e)) {
        e.fly.apply(*frame);
    }
    frame->camera.ev100 += e.exposure; // It belongs to the view.
    // The game is always lit (RFC 0006 §3.8).
    const bool solid =
        e.look == ViewSettings::Look::Solid || e.look == ViewSettings::Look::SolidEntity;
    frame->view = debugViewOf(e.play && solid ? ViewSettings::Look::Lit : e.look);
    if (e.redraw.converging()) {
        frame->accumulation = renderer::Accumulation::Converge;
        frame->resetHistory = frame->resetHistory || e.redraw.reference() == 0.0F;
    } else if (e.redraw.reference() == 1.0F) {
        target.referenceSplit = e.split;
    }
    constexpr double kLongest = 0.1;
    frame->deltaSeconds =
        static_cast<float>(std::min(static_cast<double>(now - e.lastDrawn) * 1e-9, kLongest));
    if (e.resized) {
        // A fixed scale needs no search for one that fits, at each size of a drag.
        frame->upscaling = renderer::Taau{.renderScale = 0.5F};
    } else if (playing(e)) {
        const runtime::Settings settings; // As the game starts with.
        frame->upscaling =
            runtime::upscalingOf(settings.renderScale, settings.frameRate, settings.upscaler);
    } else if (e.redraw.converging()) {
        frame->upscaling = renderer::NoUpscale{};
    } else {
        frame->upscaling = renderer::FitMemory{};
    }
    if (e.pick) {
        target.readbacks = renderer::Readback::Pick;
        target.pickPixel = e.pick->pixel;
    }
    return e.renderer->renderFrame(*frame, target);
}

/// Draws and presents a frame; false if the window takes none now.
[[nodiscard]] Result<bool> present(Editor& e, renderer::SceneMode mode,
                                   const renderer::TargetRect& scene, std::uint64_t now) {
    if (auto begun = e.device->beginFrame(); !begun) {
        return std::unexpected(begun.error());
    }
    const auto acquired = e.device->acquireNextImage(e.swapchain, e.window->framebufferExtent());
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (!acquired->has_value()) {
        return false;
    }
    const rhi::SwapchainInfo info = e.device->swapchainInfo(e.swapchain);
    const auto preset = info.encoding == rhi::DisplayEncoding::Sdr
                            ? renderer::DrtPreset::Sdr
                            : renderer::DrtPreset::Hdr1000Rec2020;
    const renderer::DisplayTransform transform =
        renderer::drtPreset(preset, renderer::DrtLook::Aces, 0.0, std::nullopt);
    e.device->setHdrMetadata(e.swapchain, renderer::hdrMetadata(transform));
    renderer::FrameTarget target{
        .swapchain = e.swapchain,
        .swapchainImage = (*acquired)->texture,
        .extent = info.extent,
        .encoding = info.encoding,
        .displayTransform = transform,
        .overlay = renderer::OverlayRecorder{.record = recordInterfaces, .context = &e},
        .scene = mode};
    if (mode != renderer::SceneMode::None) {
        target.viewport = scene;
    }
    if (mode == renderer::SceneMode::ShowHeld) {
        target.probePixel = meteredPixel(e);
    }
    auto& panels = e.ui->quads();
    // The retained panel path is measured at 4K. Overlay layers owned by the game or the
    // document preview need independent damage tracking.
    constexpr std::uint64_t k4kPixels = std::uint64_t{3840} * 2160;
    const auto pixels = std::uint64_t{info.extent.width} * info.extent.height;
    if (mode == renderer::SceneMode::ShowHeld && !e.play && !e.uiPreview && !e.resized &&
        pixels >= k4kPixels) {
        const auto damage = panels.damage(info.extent);
        // A large repaint is already close to the cost of encoding the whole window. Let
        // it write directly to the swapchain so it does not also pay for the full copy.
        if (damage && std::uint64_t{damage->width} * damage->height <= pixels / 2) {
            target.overlay->recordArea = recordPanelArea;
            target.overlayDamage = damage;
        }
    } else {
        panels.forgetDamage();
    }
    const auto rendered = mode == renderer::SceneMode::RenderAndHold
                              ? renderScene(e, target, now)
                              : e.renderer->renderFrame({}, target);
    if (!rendered) {
        panels.forgetDamage();
        e.device->abandonAcquiredImage(e.swapchain);
        return std::unexpected(rendered.error());
    }
    if (auto presented = e.device->present(e.swapchain); !presented) {
        panels.forgetDamage();
        return std::unexpected(presented.error());
    }
    if (target.probePixel) {
        const auto read = e.renderer->readback();
        if (!read) {
            return std::unexpected(read.error());
        }
        e.shell->showLight(read->probeNits, e.renderer->stats().ev100);
        e.metered = target.probePixel;
    } else if (mode == renderer::SceneMode::RenderAndHold) {
        e.metered.reset();
    }
    e.redraw.drawn(mode);
    e.lastDrawn = now;
    return true;
}

/// Loads what the last frame asked for. The scene is not settled before all of it is there.
[[nodiscard]] Result<void> stream(Editor& e) {
    if (auto streamed = e.assets.stream(*e.renderer); !streamed) {
        return streamed;
    }
    if (e.assets.streamingReads() > 0 ||
        e.renderer->stats().accelerationStructures.uploadedBytes > 0) {
        e.redraw.sceneRefined();
    }
    return {};
}

/// Tells the shell what the frame had at the pixel that the user clicked.
[[nodiscard]] Result<void> answerPick(Editor& e) {
    if (!e.pick) {
        return {};
    }
    const Pick pick = *e.pick;
    e.pick.reset();
    const auto read = e.renderer->readback();
    if (!read) {
        return std::unexpected(read.error());
    }
    const bool hit = read->pick && read->pick->hit;
    const runtime::Entity entity =
        hit ? shownWorld(e).registry().entityAt(read->pick->entity) : runtime::Entity{};
    if (!pick.place) {
        e.shell->showPicked(entity, pick.extend);
    } else if (const SourceAsset* asset = e.workspace->find(*pick.place)) {
        placeAsset(e, *asset,
                   {.position = hit ? read->pick->position : newPlace(e), .onto = entity});
    }
    return {};
}

/// The panels show while the pipelines of the scene build, which takes seconds at the first start.
[[nodiscard]] Result<void> checkPipelines(Editor& e) {
    if (e.pipelinesReady) {
        return {};
    }
    const auto progress = e.renderer->pipelineProgress();
    if (!progress) {
        return std::unexpected(progress.error());
    }
    e.pipelinesReady = progress->done();
    return {};
}

} // namespace

Result<void> routeEvents(Editor& e) {
    std::vector<platform::WindowEvent> events;
    if (auto polled = e.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            leave(e, Editor::Outside{});
        }
        if (const auto* focus = std::get_if<platform::FocusEvent>(&event.payload)) {
            e.focused = focus->focused;
        }
        if (routePlay(e, event)) {
            continue;
        }
        if (!e.shell->route(event.payload) && !playing(e)) {
            e.fly.handle(event);
        }
    }
    return {};
}

Result<void> drawFrame(Editor& e, std::uint64_t now) {
    const platform::Extent window = e.window->framebufferExtent();
    if (window.width == 0 || window.height == 0 ||
        (!e.focused && now - e.lastDrawn < kBackgroundInterval)) {
        std::this_thread::sleep_for(kIdleWait);
        return {};
    }
    if (auto checked = checkPipelines(e); !checked) {
        return checked;
    }
    followView(e, now);
    followComparison(e);
    const renderer::TargetRect scene = updatePanels(e, window, now);
    const bool visible = e.pipelinesReady && e.file && scene.extent.width >= kLeastPixels &&
                         scene.extent.height >= kLeastPixels;
    if (e.pick && visible) {
        e.redraw.sceneNeeded();
    }
    const auto metered = visible ? meteredPixel(e) : std::nullopt;
    if (metered && metered != e.metered) {
        e.redraw.overlayChanged();
    }
    const auto mode = e.redraw.next(visible);
    followPicture(e, !mode);
    if (!mode) {
        std::this_thread::sleep_for(kIdleWait);
        return {};
    }
    const auto milliseconds = static_cast<float>(static_cast<double>(now - e.lastDrawn) * 1e-6);
    const auto drawn = present(e, *mode, scene, now);
    if (!drawn) {
        return std::unexpected(drawn.error());
    }
    if (!*drawn) {
        std::this_thread::sleep_for(kIdleWait);
        return {};
    }
    if (*mode == renderer::SceneMode::RenderAndHold) {
        e.shell->showFrame(e.renderer->stats(), e.device->timestampPeriod(), milliseconds);
        if (auto answered = answerPick(e); !answered) {
            return answered;
        }
        if (auto streamed = stream(e); !streamed) {
            return streamed;
        }
    }
    // Before the events of the next frame.
    return e.device->waitForInput();
}

} // namespace kagami::editor
