// SPDX-License-Identifier: Apache-2.0
// Stages 6 to 8 (Charter §13): the DRT, the UI overlay and the single output encoding, which
// composites the overlay in linear light (docs/ui.md §2), plus menu-only frames.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <cmath>
#include <cstdint>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rhi::TextureUsage kReadable = rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc;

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

[[nodiscard]] Result<void> validateTarget(const rhi::Device& device, const FrameTarget& target) {
    if (target.extent.width == 0 || target.extent.height == 0) {
        return makeError(ErrorCode::InvalidArgument, "frame target has a zero extent");
    }
    // !(>) also rejects NaN.
    if (!(target.paperWhiteNits > 0.0F) || target.paperWhiteNits > 10000.0F) {
        return makeError(ErrorCode::InvalidArgument, "paper white outside (0, 10000] cd/m2");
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
    if (auto r = prepareReadbacks(frame, target.extent); !r) {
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

void Renderer::Impl::declareDrt(const FrameDesc& frame, const OutputSetup& output) {
    view = frame.view == DebugView::InstanceIds ? gpu::kViewInstanceIds : gpu::kViewLit;
    ids.hudless =
        createNativeTarget(rhi::Format::Rgba16Float, rhi::TextureUsage::Storage, "hudless");
    const float tanHalfY =
        frame.camera.orthographicHeight > 0.0F ? 0.0F : std::tan(0.5F * frame.camera.verticalFov);
    const float aspect =
        static_cast<float>(nativeExtent.width) / static_cast<float>(nativeExtent.height);
    const gpu::Float2 tanHalfFov{tanHalfY * aspect, tanHalfY};
    const std::uint32_t look =
        output.transform.look == DrtLook::Agx ? gpu::kLookAgx : gpu::kLookAces;
    auto pass =
        graph.addPass("drt", rhi::QueueType::Graphics,
                      [this, acesAddress = output.acesAddress, look, vignette = frame.vignette,
                       tanHalfFov](rg::PassContext& c) {
                          const bool bloom = ids.bloom.intensity > 0.0F;
                          const gpu::DrtParams p{.frame = frameAddress,
                                                 .aces = acesAddress,
                                                 .radiance = storageSlot(c, ids.output),
                                                 .visibility = storageSlot(c, ids.visibility),
                                                 .hudless = storageSlot(c, ids.hudless),
                                                 .view = view,
                                                 .look = look,
                                                 .vignette = vignette,
                                                 .tanHalfFov = tanHalfFov,
                                                 .bloom = bloom ? storageSlot(c, ids.bloom.sum) : 0,
                                                 .bloomExtent = {(nativeExtent.width + 1) / 2,
                                                                 (nativeExtent.height + 1) / 2},
                                                 .bloomIntensity = ids.bloom.intensity};
                          c.commands().bindPipeline(pipelines.drt);
                          c.commands().pushConstants(p);
                          c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
                      });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.output, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    if (ids.bloom.intensity > 0.0F) {
        pass.read(ids.bloom.sum, rg::Access::StorageRead, kCompute);
    }
    ids.hudless = pass.write(ids.hudless, rg::Access::StorageWrite, kCompute);
}

Result<void> Renderer::Impl::declareEncode(const FrameTarget& target) {
    // The UI of such a target joins in Device::present(), over the generated frame as well.
    const bool generates = generatesFrames(target);
    if (target.overlay) {
        const auto ui = generates ? importPresentUi()
                                  : createNativeTarget(rhi::Format::Rgba16Float,
                                                       rhi::TextureUsage::ColorAttachment |
                                                           rhi::TextureUsage::Storage,
                                                       "ui_color_and_alpha");
        if (!ui) {
            return std::unexpected(ui.error());
        }
        const auto drawn =
            target.overlay->record(target.overlay->context, graph, *ui, nativeExtent);
        if (!drawn) {
            return std::unexpected(drawn.error());
        }
        if (*drawn != *ui) {
            ids.ui = *drawn;
        }
    }
    const bool toSwapchain = target.swapchain.isValid();
    ids.target = toSwapchain
                     ? graph.importSwapchainImage(target.swapchain, target.swapchainImage)
                     : createNativeTarget(displayFormat(target.encoding), kReadable, "display");
    encode = gpu::EncodeParams{.extent = {nativeExtent.width, nativeExtent.height},
                               .hudless = 0,
                               .target = 0,
                               .encoding = encodingConstant(target.encoding),
                               .testPattern = target.testPattern ? 1U : 0U,
                               .ui = 0,
                               // UI white is the SDR reference white: code value 255.
                               .paperWhiteNits = target.encoding == rhi::DisplayEncoding::Sdr
                                                     ? 100.0F
                                                     : target.paperWhiteNits};
    auto pass =
        graph.addPass("encode", rhi::QueueType::Graphics, [this, generates](rg::PassContext& c) {
            gpu::EncodeParams p = encode;
            p.hudless = ids.hudless.isValid() ? storageSlot(c, ids.hudless) : 0;
            p.ui = ids.ui.isValid() && !generates ? storageSlot(c, ids.ui) : 0;
            p.target = storageSlot(c, ids.target);
            c.commands().bindPipeline(pipelines.encode);
            c.commands().pushConstants(p);
            c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
        });
    if (ids.hudless.isValid()) {
        pass.read(ids.hudless, rg::Access::StorageRead, kCompute);
    }
    if (ids.ui.isValid()) {
        const rg::ResourceState read{.access = rg::Access::StorageRead, .stages = kCompute};
        if (generates) {
            graph.exportTexture(ids.ui, read);
        } else {
            pass.read(ids.ui, read.access, read.stages);
        }
    }
    ids.target = pass.write(ids.target, rg::Access::StorageWrite, kCompute);
    if (toSwapchain) {
        graph.exportTexture(ids.target, rg::ResourceState{.access = rg::Access::Present});
    } else {
        pass.sideEffect();
    }
    return {};
}

Result<void> Renderer::Impl::executeFrame(const FrameTarget& target, std::uint32_t slotIndex,
                                          const Vec3d& origin) {
    const bool wantsReadback = target.readbacks != Readback::None;
    ReadbackLayout layout{};
    if (wantsReadback) {
        auto declared = declareReadbacks(target, slots.at(slotIndex));
        if (!declared) {
            return std::unexpected(declared.error());
        }
        layout = *declared;
    }
    if (auto r = graph.execute(); !r) {
        return r;
    }
    commitPresentUi(target);
    if (wantsReadback) {
        readback = {.valid = true,
                    .slot = slotIndex,
                    .extent = nativeExtent,
                    .encoding = target.encoding,
                    .flags = target.readbacks,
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

Result<void> Renderer::Impl::renderMenu(const FrameTarget& target) {
    if (auto valid = validateTarget(*device, target); !valid) {
        return valid;
    }
    if (target.readbacks != Readback::None && target.readbacks != Readback::Display) {
        return makeError(ErrorCode::InvalidArgument, "a menu-only frame reads back Display only");
    }
    // Without waitPipelines(): a loading screen shows while the 3D pipelines still build.
    menuShown = true;
    nativeExtent = target.extent;
    nativeGroups = {(nativeExtent.width + 7) / 8, (nativeExtent.height + 7) / 8};
    graph.reset();
    ids = {};
    if (auto r = declareEncode(target); !r) {
        return r;
    }
    return executeFrame(
        target, static_cast<std::uint32_t>(device->frameIndex() % rhi::kFramesInFlight), {});
}

} // namespace kagami::renderer
