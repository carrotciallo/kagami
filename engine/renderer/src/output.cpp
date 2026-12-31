// SPDX-License-Identifier: Apache-2.0
// Stages 6 to 8 (Charter §13): the DRT, the UI overlay and the single output encoding, which
// composites the overlay in linear light (docs/ui.md §2), plus the frames without 3D passes.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kHeldState{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr rhi::TextureUsage kReadable = rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc;
constexpr rg::ResourceState kDisplayRead{.access = rg::Access::TransferSrc};

/// Dispatch groups extend to the next boundary. Draw UI in all pixels read by those groups.
[[nodiscard]] rhi::RenderingArea encodeArea(platform::Extent extent,
                                            std::optional<rhi::RenderingArea> damage) {
    if (!damage || damage->x > extent.width || damage->y > extent.height ||
        damage->width > extent.width - damage->x || damage->height > extent.height - damage->y) {
        return {0, 0, extent.width, extent.height};
    }
    if (damage->width == 0 || damage->height == 0) {
        return {};
    }
    const auto x = damage->x / 8 * 8;
    const auto y = damage->y / 8 * 8;
    const auto right = std::min((damage->x + damage->width + 7) / 8 * 8, extent.width);
    const auto bottom = std::min((damage->y + damage->height + 7) / 8 * 8, extent.height);
    return {x, y, right - x, bottom - y};
}

[[nodiscard]] rhi::Format displayFormat(rhi::DisplayEncoding encoding) {
    switch (encoding) {
    case rhi::DisplayEncoding::Sdr:
        return rhi::Format::Rgba8Unorm;
    case rhi::DisplayEncoding::Hdr10:
        return rhi::Format::A2b10g10r10Unorm;
    case rhi::DisplayEncoding::Scrgb:
        return rhi::Format::Rgba16Float;
    }
    return rhi::Format::Undefined;
}

[[nodiscard]] std::uint32_t encodingConstant(rhi::DisplayEncoding encoding) {
    switch (encoding) {
    case rhi::DisplayEncoding::Sdr:
        return gpu::kEncodingSrgb;
    case rhi::DisplayEncoding::Hdr10:
        return gpu::kEncodingPq;
    case rhi::DisplayEncoding::Scrgb:
        return gpu::kEncodingScrgb;
    }
    return gpu::kEncodingSrgb;
}

[[nodiscard]] std::uint32_t viewConstant(DebugView view) noexcept {
    switch (view) {
    case DebugView::Lit:
        return gpu::kViewLit;
    case DebugView::InstanceIds:
        return gpu::kViewInstanceIds;
    case DebugView::Solid:
        return gpu::kViewSolid;
    case DebugView::SolidEntity:
        return gpu::kViewSolidEntity;
    case DebugView::FalseColor:
        return gpu::kViewFalseColor;
    }
    return gpu::kViewLit;
}

[[nodiscard]] Result<void> validateTarget(const rhi::Device& device, const FrameTarget& target) {
    if (target.extent.width == 0 || target.extent.height == 0) {
        return makeError(ErrorCode::InvalidArgument, "frame target has a zero extent");
    }
    // !(>) also rejects NaN.
    if (!(target.paperWhiteNits > 0.0F) || target.paperWhiteNits > 10000.0F) {
        return makeError(ErrorCode::InvalidArgument, "paper white outside (0, 10000] cd/m2");
    }
    if (target.referenceSplit) {
        const float split = *target.referenceSplit;
        if (std::isnan(split) || split < 0.0F || split > 1.0F) {
            return makeError(ErrorCode::InvalidArgument, "reference split outside [0, 1]");
        }
    }
    if (target.viewport) {
        const TargetRect& v = *target.viewport;
        const auto inside = [](std::uint32_t at, std::uint32_t size, std::uint32_t whole) {
            return size > 0 && size <= whole && at <= whole - size;
        };
        if (!inside(v.x, v.extent.width, target.extent.width) ||
            !inside(v.y, v.extent.height, target.extent.height)) {
            return makeError(ErrorCode::InvalidArgument, "the viewport is not inside the target");
        }
    }
    if (target.overlay && target.overlay->record == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "overlay without a recorder");
    }
    if (!target.swapchain.isValid()) {
        return {};
    }
    if (!device.swapchainInfo(target.swapchain).storageUsage) {
        return makeError(ErrorCode::Unsupported, "swapchain images lack storage usage");
    }
    if (has(target.readbacks, Readback::Display)) {
        return makeError(ErrorCode::InvalidArgument, "display readback needs an offscreen target");
    }
    if (device.swapchainInfo(target.swapchain).frameGeneration &&
        (target.viewport || target.scene == SceneMode::ShowHeld)) {
        return makeError(ErrorCode::Unsupported,
                         "frame generation needs a rendered scene that fills the window");
    }
    return {};
}

/// The target's display transform, or an error if its encoding cannot carry it (§10.3).
[[nodiscard]] Result<DisplayTransform> displayTransform(const FrameTarget& target) {
    const bool sdr = target.encoding == rhi::DisplayEncoding::Sdr;
    const DisplayTransform transform = target.displayTransform.value_or(
        drtPreset(sdr ? DrtPreset::Sdr : DrtPreset::Hdr1000Rec2020, DrtLook::Aces, 0.0, {}));
    if (sdr && (transform.peakNits != 100.0F || transform.limiting != color::kRec709)) {
        return makeError(ErrorCode::InvalidArgument,
                         "SDR output takes only the 100 cd/m2 Rec.709 display transform");
    }
    // AgX-HDR keeps 203 cd/m2 paper white; ACES 2.0 is parameterized up to 10000 cd/m2.
    if (!sdr && (std::isnan(transform.peakNits) || transform.peakNits < 203.0F ||
                 transform.peakNits > 10000.0F)) {
        return makeError(ErrorCode::InvalidArgument, "HDR display peak outside [203, 10000] cd/m2");
    }
    return transform;
}

} // namespace

Result<Renderer::Impl::OutputSetup> Renderer::Impl::prepareOutput(const FrameDesc& frame,
                                                                  const FrameTarget& target) {
    if (auto valid = validateTarget(*device, target); !valid) {
        return std::unexpected(valid.error());
    }
    frameReadbacks = target.readbacks;
    if (auto r = prepareReadbacks(frame, sceneRect(target).extent); !r) {
        return std::unexpected(r.error());
    }
    const auto transform = displayTransform(target);
    if (!transform) {
        return std::unexpected(transform.error());
    }
    const auto params = acesParams(*transform, target.encoding != rhi::DisplayEncoding::Sdr);
    if (!params) {
        return std::unexpected(params.error());
    }
    return OutputSetup{.transform = *transform, .acesAddress = *params};
}

Result<void> Renderer::Impl::declareOutput(const FrameDesc& frame, const FrameTarget& target,
                                           const OutputSetup& output) {
    if (auto r = declareDrt(frame, target, output); !r) {
        return r;
    }
    const bool updateHeldRadiance = target.scene == SceneMode::RenderAndHold;
    const bool updateReference = updateHeldRadiance && !isSolidView(frame.view) &&
                                 frame.accumulation == Accumulation::Converge;
    const bool referenceUsedHeldRef =
        ids.reference.isValid() && heldReference.written && heldReference.extent == nativeExtent;
    const bool referenceUsedHeldRad = ids.reference.isValid() && !referenceUsedHeldRef;
    if (updateReference) {
        if (auto r = declareHoldRadiance(heldReference, "hold_reference", "held_reference",
                                         referenceUsedHeldRef ? ids.reference : rg::TextureId{});
            !r) {
            return r;
        }
    } else if (referenceUsedHeldRef) {
        graph.exportTexture(ids.reference, kHeldState);
    }
    if (updateHeldRadiance) {
        if (auto r = declareHoldRadiance(heldRadiance, "hold_radiance", "held_radiance",
                                         referenceUsedHeldRad ? ids.reference : rg::TextureId{});
            !r) {
            return r;
        }
    } else if (referenceUsedHeldRad) {
        graph.exportTexture(ids.reference, kHeldState);
    }
    return declareEncode(target);
}

Result<rg::TextureId> Renderer::Impl::importHeld() {
    if (held.extent != nativeExtent) {
        device->destroyTexture(held.texture);
        held = {};
        auto texture = device->createTexture({.width = nativeExtent.width,
                                              .height = nativeExtent.height,
                                              .format = rhi::Format::Rgba16Float,
                                              .usage = rhi::TextureUsage::Storage,
                                              .category = rhi::MemoryCategory::TransientTargets,
                                              .debugName = "held_scene"});
        if (!texture) {
            return std::unexpected(texture.error());
        }
        held = {.texture = *texture, .extent = nativeExtent};
    }
    return graph.importTexture(
        held.texture,
        {.state = held.written ? kHeldState : rg::ResourceState{}, .name = "held_scene"});
}

Result<rg::TextureId> Renderer::Impl::importHeldRadiance(HeldScene& slot, std::string_view name) {
    if (slot.extent != nativeExtent) {
        device->destroyTexture(slot.texture);
        slot = {};
        auto texture = device->createTexture(
            {.width = nativeExtent.width,
             .height = nativeExtent.height,
             .format = rhi::Format::Rgba32Float,
             .usage = rhi::TextureUsage::Storage | rhi::TextureUsage::TransferDst,
             .category = rhi::MemoryCategory::TransientTargets,
             .debugName = name});
        if (!texture) {
            return std::unexpected(texture.error());
        }
        slot = {.texture = *texture, .extent = nativeExtent};
    }
    return graph.importTexture(
        slot.texture, {.state = slot.written ? kHeldState : rg::ResourceState{}, .name = name});
}

Result<void> Renderer::Impl::declareHoldRadiance(HeldScene& slot, std::string_view passName,
                                                 std::string_view texName, rg::TextureId existing) {
    rg::TextureId dst = existing;
    if (!dst.isValid()) {
        auto imported = importHeldRadiance(slot, texName);
        if (!imported) {
            return std::unexpected(imported.error());
        }
        dst = *imported;
    }
    auto pass = graph.addPass(passName, rhi::QueueType::Graphics, [this, dst](rg::PassContext& c) {
        c.commands().copyTexture(c.texture(ids.output), 0, c.texture(dst), 0);
    });
    pass.read(ids.output, rg::Access::TransferSrc);
    dst = pass.write(dst, rg::Access::TransferDst);
    graph.exportTexture(dst, kHeldState);
    return {};
}

Result<void> Renderer::Impl::declareDrt(const FrameDesc& frame, const FrameTarget& target,
                                        const OutputSetup& output) {
    view = viewConstant(frame.view);
    const Result<rg::TextureId> hudless =
        target.scene == SceneMode::RenderAndHold
            ? importHeld()
            : createNativeTarget(rhi::Format::Rgba16Float, rhi::TextureUsage::Storage, "hudless");
    if (!hudless) {
        return std::unexpected(hudless.error());
    }
    ids.hudless = *hudless;
    float referenceSplitX = -1.0F;
    if (target.referenceSplit && !isSolidView(frame.view) && frame.view != DebugView::InstanceIds) {
        if (heldReference.written && heldReference.extent == nativeExtent) {
            auto ref = importHeldRadiance(heldReference, "held_reference");
            if (!ref) {
                return std::unexpected(ref.error());
            }
            ids.reference = *ref;
            referenceSplitX = *target.referenceSplit;
        } else if (heldRadiance.written && heldRadiance.extent == nativeExtent) {
            auto ref = importHeldRadiance(heldRadiance, "held_radiance");
            if (!ref) {
                return std::unexpected(ref.error());
            }
            ids.reference = *ref;
            referenceSplitX = *target.referenceSplit;
        }
    }
    const float tanHalfY =
        frame.camera.orthographicHeight > 0.0F ? 0.0F : std::tan(0.5F * frame.camera.verticalFov);
    const float aspect =
        static_cast<float>(nativeExtent.width) / static_cast<float>(nativeExtent.height);
    const gpu::Float2 tanHalfFov{tanHalfY * aspect, tanHalfY};
    const std::uint32_t look =
        output.transform.look == DrtLook::Agx ? gpu::kLookAgx : gpu::kLookAces;
    const float paperWhiteNits =
        target.encoding == rhi::DisplayEncoding::Sdr ? 100.0F : target.paperWhiteNits;
    auto pass = graph.addPass(
        "drt", rhi::QueueType::Graphics,
        [this, acesAddress = output.acesAddress, look, vignette = frame.vignette, tanHalfFov,
         referenceSplitX, paperWhiteNits](rg::PassContext& c) {
            const bool bloom = ids.bloom.intensity > 0.0F;
            const gpu::DrtParams p{
                .frame = frameAddress,
                .aces = acesAddress,
                .radiance = storageSlot(c, ids.output),
                .visibility = storageSlot(c, ids.visibility),
                .hudless = storageSlot(c, ids.hudless),
                .view = view,
                .look = look,
                .vignette = vignette,
                .tanHalfFov = tanHalfFov,
                .bloom = bloom ? storageSlot(c, ids.bloom.sum) : 0,
                .bloomExtent = {(nativeExtent.width + 1) / 2, (nativeExtent.height + 1) / 2},
                .bloomIntensity = ids.bloom.intensity,
                .referenceSplitX = referenceSplitX,
                .referenceSlot = ids.reference.isValid() ? storageSlot(c, ids.reference) : 0U,
                .paperWhiteNits = paperWhiteNits};
            c.commands().bindPipeline(pipelines.drt);
            c.commands().pushConstants(p);
            c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.output, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    if (ids.reference.isValid()) {
        pass.read(ids.reference, rg::Access::StorageRead, kCompute);
    }
    if (ids.bloom.intensity > 0.0F) {
        pass.read(ids.bloom.sum, rg::Access::StorageRead, kCompute);
    }
    ids.hudless = pass.write(ids.hudless, rg::Access::StorageWrite, kCompute);
    if (target.scene == SceneMode::RenderAndHold) {
        graph.exportTexture(ids.hudless, kHeldState);
    }
    return {};
}

rhi::RenderingArea Renderer::Impl::prepareHeldDisplay(const FrameTarget& target,
                                                      const TargetRect& viewport, float paperWhite,
                                                      bool generates) {
    heldDisplayFrame = {};
    bool eligible = false;
    if constexpr (!KAGAMI_SHIPPING) {
        eligible = target.scene == SceneMode::ShowHeld && !generates && target.overlay &&
                   target.overlay->recordArea != nullptr;
    }
    if (eligible) {
        const auto format = target.swapchain.isValid()
                                ? device->swapchainInfo(target.swapchain).format
                                : displayFormat(target.encoding);
        if (heldDisplay.extent != outputExtent || heldDisplay.format != format) {
            device->destroyTexture(heldDisplay.texture);
            heldDisplay = {};
            auto texture = device->createTexture({.width = outputExtent.width,
                                                  .height = outputExtent.height,
                                                  .format = format,
                                                  .usage = kReadable,
                                                  .category = rhi::MemoryCategory::TransientTargets,
                                                  .debugName = "held_display"});
            if (texture) {
                heldDisplay = {.texture = *texture, .extent = outputExtent, .format = format};
            }
        }
        if (heldDisplay.texture.isValid()) {
            heldDisplayFrame = graph.importTexture(
                heldDisplay.texture,
                {.state = heldDisplay.written ? kDisplayRead : rg::ResourceState{},
                 .name = "held_display"});
        }
        const bool reuse =
            heldDisplayFrame.isValid() && heldDisplay.written &&
            heldDisplay.encoding == target.encoding && heldDisplay.viewport == viewport &&
            heldDisplay.paperWhite == paperWhite && heldDisplay.testPattern == target.testPattern;
        // Publish only after graph execution succeeds.
        heldDisplay.written = false;
        heldDisplay.encoding = target.encoding;
        heldDisplay.viewport = viewport;
        heldDisplay.paperWhite = paperWhite;
        heldDisplay.testPattern = target.testPattern;
        return encodeArea(outputExtent, reuse ? target.overlayDamage : std::nullopt);
    }
    if (heldDisplay.texture.isValid()) {
        device->destroyTexture(heldDisplay.texture);
        heldDisplay = {};
    }
    return encodeArea(outputExtent, std::nullopt);
}

Result<void> Renderer::Impl::declareOverlay(const OverlayRecorder& overlay, rhi::RenderingArea area,
                                            bool generates) {
    const auto ui = generates
                        ? importPresentUi()
                        : graph.createTexture({.width = outputExtent.width,
                                               .height = outputExtent.height,
                                               .format = rhi::Format::Rgba16Float,
                                               .usage = rhi::TextureUsage::ColorAttachment |
                                                        rhi::TextureUsage::Storage,
                                               .category = rhi::MemoryCategory::TransientTargets,
                                               .debugName = "ui_color_and_alpha"});
    if (!ui) {
        return std::unexpected(ui.error());
    }
    const bool full = area.width == outputExtent.width && area.height == outputExtent.height;
    const auto drawn = full ? overlay.record(overlay.context, graph, *ui, outputExtent)
                            : overlay.recordArea(overlay.context, graph, *ui, outputExtent, area);
    if (!drawn) {
        return std::unexpected(drawn.error());
    }
    if (*drawn != *ui) {
        ids.ui = *drawn;
    }
    return {};
}

void Renderer::Impl::declareEncodePass(rhi::RenderingArea area, bool generates, bool standalone) {
    auto pass = graph.addPass(
        "encode", rhi::QueueType::Graphics, [this, generates, area](rg::PassContext& c) {
            gpu::EncodeParams p = encode;
            p.hudless = ids.hudless.isValid() ? storageSlot(c, ids.hudless) : 0;
            p.ui = ids.ui.isValid() && !generates ? storageSlot(c, ids.ui) : 0;
            p.target = storageSlot(c, ids.target);
            c.commands().bindPipeline(pipelines.encode);
            c.commands().pushConstants(p);
            c.commands().dispatch((area.width + 7) / 8, (area.height + 7) / 8, 1);
        });
    if (ids.hudless.isValid()) {
        pass.read(ids.hudless, rg::Access::StorageRead, kCompute);
    }
    if (ids.ui.isValid()) {
        if (generates) {
            graph.exportTexture(ids.ui, {rg::Access::StorageRead, kCompute});
        } else {
            pass.read(ids.ui, rg::Access::StorageRead, kCompute);
        }
    }
    ids.target = pass.write(ids.target, rg::Access::StorageWrite, kCompute);
    if (standalone) {
        pass.sideEffect();
    }
}

Result<void> Renderer::Impl::declareEncode(const FrameTarget& target) {
    // The UI of such a target joins in Device::present(), over the generated frame as well.
    const bool generates = generatesFrames(target);
    const bool toSwapchain = target.swapchain.isValid();
    const TargetRect viewport = sceneRect(target);
    const float paperWhite =
        target.encoding == rhi::DisplayEncoding::Sdr ? 100.0F : target.paperWhiteNits;
    const auto area = prepareHeldDisplay(target, viewport, paperWhite, generates);
    const bool cached = heldDisplayFrame.isValid();

    if (target.overlay && area.width != 0) {
        if (auto drawn = declareOverlay(*target.overlay, area, generates); !drawn) {
            return drawn;
        }
    }
    const auto present = toSwapchain
                             ? graph.importSwapchainImage(target.swapchain, target.swapchainImage)
                             : rg::TextureId{};
    if (cached) {
        ids.target = heldDisplayFrame;
    } else if (toSwapchain) {
        ids.target = present;
    } else {
        ids.target = graph.createTexture({.width = outputExtent.width,
                                          .height = outputExtent.height,
                                          .format = displayFormat(target.encoding),
                                          .usage = kReadable,
                                          .category = rhi::MemoryCategory::TransientTargets,
                                          .debugName = "display"});
    }
    if (area.width != 0) {
        encode = gpu::EncodeParams{.extent = {outputExtent.width, outputExtent.height},
                                   .origin = {area.x, area.y},
                                   .sceneOrigin = {viewport.x, viewport.y},
                                   .sceneExtent = {viewport.extent.width, viewport.extent.height},
                                   .hudless = 0,
                                   .target = 0,
                                   .encoding = encodingConstant(target.encoding),
                                   .testPattern = target.testPattern ? 1U : 0U,
                                   .ui = 0,
                                   .paperWhiteNits = paperWhite};
        declareEncodePass(area, generates, !toSwapchain && !cached);
    }

    auto output = ids.target;
    if (cached) {
        graph.exportTexture(ids.target, kDisplayRead);
        if (toSwapchain) {
            auto copy = graph.addPass(
                "held_present_copy", rhi::QueueType::Graphics, [this, present](rg::PassContext& c) {
                    c.commands().copyTexture(c.texture(ids.target), 0, c.texture(present), 0);
                });
            copy.read(ids.target, rg::Access::TransferSrc);
            output = copy.write(present, rg::Access::TransferDst);
        }
    }
    if (toSwapchain) {
        graph.exportTexture(output, {.access = rg::Access::Present});
    }
    return {};
}

Result<void> Renderer::Impl::executeFrame(const FrameTarget& target, std::uint32_t slotIndex,
                                          const Vec3d& origin) {
    const bool wantsReadback = target.readbacks != Readback::None || target.probePixel.has_value();
    ReadbackLayout layout{};
    if (wantsReadback) {
        auto declared = declareReadbacks(target, slots.at(slotIndex));
        if (!declared) {
            return std::unexpected(declared.error());
        }
        layout = *declared;
    }
    if (auto r = graph.execute(); !r) {
        heldDisplay.written = false;
        return r;
    }
    heldDisplay.written = heldDisplayFrame.isValid();
    commitPresentUi(target);
    if (wantsReadback) {
        readback = {.valid = true,
                    .slot = slotIndex,
                    .extent = nativeExtent,
                    .displayExtent = outputExtent,
                    .encoding = target.encoding,
                    .flags = target.readbacks,
                    .hasProbe = target.probePixel.has_value(),
                    .layout = layout,
                    .origin = origin,
                    .done = ids.readback.isValid() ? graph.exportSyncPoint(ids.readback)
                                                   : rhi::SyncPoint{},
                    .denoiserDone = ids.denoiserReadback.isValid()
                                        ? graph.exportSyncPoint(ids.denoiserReadback)
                                        : rhi::SyncPoint{}};
    }
    return {};
}

Result<void> Renderer::Impl::renderOverlay(const FrameTarget& target) {
    if (auto valid = validateTarget(*device, target); !valid) {
        return valid;
    }
    if (target.readbacks != Readback::None && target.readbacks != Readback::Display) {
        return makeError(ErrorCode::InvalidArgument,
                         "a frame without 3D passes reads back Display only");
    }
    const platform::Extent extent = sceneRect(target).extent;
    const bool shows = target.scene == SceneMode::ShowHeld;
    if (shows && (!held.written || held.extent != extent)) {
        return makeError(ErrorCode::InvalidArgument, "no image of this size is held");
    }
    if (target.probePixel && (!shows || !heldRadiance.written || heldRadiance.extent != extent)) {
        return makeError(ErrorCode::InvalidArgument, "no radiance of this size is held");
    }
    // Without waitPipelines(): a loading screen shows while the 3D pipelines still build.
    if (target.probePixel) {
        if (auto ready = waitPipelines(); !ready) {
            return ready;
        }
    }
    menuShown = menuShown || !shows;
    nativeExtent = extent;
    outputExtent = target.extent;
    graph.reset();
    ids = {};
    if (shows) {
        const auto image = importHeld();
        if (!image) {
            return std::unexpected(image.error());
        }
        ids.hudless = *image;
        graph.exportTexture(ids.hudless, kHeldState);
        if (target.probePixel) {
            const auto radiance = importHeldRadiance(heldRadiance, "held_radiance");
            if (!radiance) {
                return std::unexpected(radiance.error());
            }
            ids.output = *radiance;
            graph.exportTexture(ids.output, kHeldState);
        }
    }
    if (auto r = declareEncode(target); !r) {
        return r;
    }
    if (auto r = executeFrame(
            target, static_cast<std::uint32_t>(device->frameIndex() % rhi::kFramesInFlight), {});
        !r) {
        return r;
    }
    lastUsedSolidView = false;
    lastBuiltAccelerationStructures = false;
    lastTracedRays = false;
    return {};
}

} // namespace kagami::renderer
