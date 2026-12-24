// SPDX-License-Identifier: Apache-2.0
// The FSR 3.1 upscaler (docs/rendering.md §7.4): the SDK's compute passes as render-graph passes.
// Extents, jitter and the native colour history are the ones of TAAU (taau.cpp).

#include "history_textures.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kSampled{.access = rg::Access::SampledRead, .stages = kCompute};
constexpr rhi::TextureUsage kUsage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled;

/// The pyramids reduce a tile of 64 x 64 pixels per workgroup.
constexpr std::uint32_t kPyramidTile = 64;

struct Fsr3HistoryFormat {
    rhi::Format format;
    std::string_view name;
};
/// In the order of kFsr3Luma, kFsr3Accumulation and kFsr3LumaHistory.
constexpr std::array<Fsr3HistoryFormat, kFsr3TextureCount> kHistoryFormats{{
    {.format = rhi::Format::R16Float, .name = "fsr3_luma"},
    {.format = rhi::Format::R8Unorm, .name = "fsr3_accumulation"},
    {.format = rhi::Format::Rgba16Float, .name = "fsr3_luma_history"},
}};

[[nodiscard]] rhi::TextureDesc textureDesc(platform::Extent extent, rhi::Format format,
                                           std::string_view name) {
    return {.width = std::max(extent.width, 1U),
            .height = std::max(extent.height, 1U),
            .format = format,
            .usage = kUsage,
            .category = rhi::MemoryCategory::TransientTargets,
            .debugName = name};
}

[[nodiscard]] std::uint32_t sampledSlot(const rg::PassContext& context, rg::TextureId id) {
    return context.device().sampledIndex(context.texture(id));
}

} // namespace

Result<void> Renderer::Impl::ensureFsr3History() {
    if (fsr3History[0][0].texture.isValid()) {
        return {};
    }
    taauValid = false;
    for (auto& set : fsr3History) {
        auto next = allocateHistoryTextures<kFsr3TextureCount>(*device, [&](std::size_t i) {
            return textureDesc(allocExtent, kHistoryFormats.at(i).format,
                               kHistoryFormats.at(i).name);
        });
        if (!next) {
            retireFsr3History();
            return std::unexpected(next.error());
        }
        set = *next;
    }
    return {};
}

void Renderer::Impl::retireFsr3History() {
    for (auto& set : fsr3History) {
        retireHistoryTextures(*device, set);
    }
}

void Renderer::Impl::declareFsr3(bool valid) {
    FrameIds::Fsr3& f = ids.fsr3;
    for (std::size_t i = 0; i < kFsr3TextureCount; ++i) {
        const auto import = [&](const HistoryTexture& h) {
            return graph.importTexture(
                h.texture, rg::ImportDesc{.state = h.written ? kSampled : rg::ResourceState{},
                                          .name = kHistoryFormats.at(i).name});
        };
        f.previous.at(i) = import(fsr3History.at(historyParity).at(i));
        f.next.at(i) = import(fsr3History.at(1 - historyParity).at(i));
    }
    const auto create = [&](std::uint32_t level, rhi::Format format, std::string_view name) {
        return graph.createTexture(textureDesc(
            {.width = allocExtent.width >> level, .height = allocExtent.height >> level}, format,
            name));
    };
    f.dilatedMotion = create(0, rhi::Format::Rg16Float, "fsr3_dilated_motion");
    f.dilatedDepth = create(0, rhi::Format::R32Float, "fsr3_dilated_depth");
    f.farthestDepth = create(0, rhi::Format::R16Float, "fsr3_farthest_depth");
    f.farthestDepthHalf = create(1, rhi::Format::R16Float, "fsr3_farthest_depth_half");
    for (std::uint32_t i = 0; i < f.shadingPyramid.size(); ++i) {
        f.shadingPyramid.at(i) = create(i + 1, rhi::Format::Rg16Float, "fsr3_shading_pyramid");
    }
    f.shadingChange = create(1, rhi::Format::R8Unorm, "fsr3_shading_change");
    f.dilatedReactive = create(0, rhi::Format::Rgba8Unorm, "fsr3_dilated_reactive");
    f.lumaInstability = create(0, rhi::Format::R16Float, "fsr3_luma_instability");
    f.newLocks = graph.createTexture(textureDesc(nativeExtent, rhi::Format::R8Unorm, "fsr3_locks"));
    f.reconstructedDepth = graph.createBuffer(
        {.size = std::uint64_t{allocExtent.width} * allocExtent.height * sizeof(std::uint32_t),
         .usage = rhi::BufferUsage::Storage,
         .category = rhi::MemoryCategory::TransientTargets,
         .debugName = "fsr3_reconstructed_depth"});

    using Slots = gpu::Fsr3Params;
    const auto add = [&](std::string_view name, rhi::PipelineHandle pipeline,
                         std::array<std::uint32_t, 2> groupCount, auto fill) {
        auto pass = graph.addPass(
            name, rhi::QueueType::Graphics,
            [this, pipeline, groupCount, valid, fill](rg::PassContext& c) {
                Slots params{.frame = frameAddress,
                             .allocatedExtent = {allocExtent.width, allocExtent.height},
                             .position = storageSlot(c, ids.gbuffer[0]),
                             .historyValid = valid ? 1U : 0U,
                             .jitterPhases = jitterPhases};
                fill(c, params);
                c.commands().bindPipeline(pipeline);
                c.commands().pushConstants(params);
                c.commands().dispatch(groupCount[0], groupCount[1], 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        return pass;
    };
    const auto read = [](rg::PassBuilder& pass, rg::TextureId id) {
        pass.read(id, rg::Access::StorageRead, kCompute);
    };
    const auto sample = [](rg::PassBuilder& pass, rg::TextureId id) {
        pass.read(id, rg::Access::SampledRead, kCompute);
    };
    const auto write = [](rg::PassBuilder& pass, rg::TextureId& id) {
        id = pass.write(id, rg::Access::StorageWrite, kCompute);
    };
    const std::array<std::uint32_t, 2> tiles{(frameExtent.width + kPyramidTile - 1) / kPyramidTile,
                                             (frameExtent.height + kPyramidTile - 1) /
                                                 kPyramidTile};
    const auto depthAddress = [this](const rg::PassContext& c) {
        return device->bufferAddress(c.buffer(ids.fsr3.reconstructedDepth));
    };

    {
        auto pass = add("fsr3_clear", pipelines.fsr3.clear, nativeGroups,
                        [this, depthAddress](const rg::PassContext& c, Slots& s) {
                            s.reconstructedDepth = depthAddress(c);
                            s.newLocks = storageSlot(c, ids.fsr3.newLocks);
                        });
        write(pass, f.newLocks);
        f.reconstructedDepth = pass.write(f.reconstructedDepth, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = add("fsr3_inputs", pipelines.fsr3.inputs, groups,
                        [this, depthAddress](const rg::PassContext& c, Slots& s) {
                            s.reconstructedDepth = depthAddress(c);
                            s.radiance = storageSlot(c, ids.radiance);
                            s.motion = storageSlot(c, ids.motion);
                            s.dilatedMotion = storageSlot(c, ids.fsr3.dilatedMotion);
                            s.dilatedDepth = storageSlot(c, ids.fsr3.dilatedDepth);
                            s.farthestDepth = storageSlot(c, ids.fsr3.farthestDepth);
                            s.lumaOut = storageSlot(c, ids.fsr3.next[kFsr3Luma]);
                        });
        for (const rg::TextureId id : {ids.radiance, ids.motion, ids.gbuffer[0]}) {
            read(pass, id);
        }
        for (rg::TextureId* id :
             {&f.dilatedMotion, &f.dilatedDepth, &f.farthestDepth, &f.next[kFsr3Luma]}) {
            write(pass, *id);
        }
        f.reconstructedDepth = pass.write(f.reconstructedDepth, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = add("fsr3_luma_pyramid", pipelines.fsr3.lumaPyramid, tiles,
                        [this](const rg::PassContext& c, Slots& s) {
                            s.luma = sampledSlot(c, ids.fsr3.next[kFsr3Luma]);
                            s.farthestDepth = storageSlot(c, ids.fsr3.farthestDepth);
                            s.farthestDepthHalf = storageSlot(c, ids.fsr3.farthestDepthHalf);
                        });
        sample(pass, f.next[kFsr3Luma]);
        read(pass, f.farthestDepth);
        write(pass, f.farthestDepthHalf);
    }
    {
        auto pass = add("fsr3_shading_pyramid", pipelines.fsr3.shadingPyramid, tiles,
                        [this](const rg::PassContext& c, Slots& s) {
                            s.luma = sampledSlot(c, ids.fsr3.next[kFsr3Luma]);
                            s.previousLuma = sampledSlot(c, ids.fsr3.previous[kFsr3Luma]);
                            s.dilatedMotion = storageSlot(c, ids.fsr3.dilatedMotion);
                            for (std::size_t i = 0; i < s.shadingPyramid.size(); ++i) {
                                s.shadingPyramid.at(i) =
                                    storageSlot(c, ids.fsr3.shadingPyramid.at(i));
                            }
                        });
        sample(pass, f.next[kFsr3Luma]);
        sample(pass, f.previous[kFsr3Luma]);
        read(pass, f.dilatedMotion);
        for (rg::TextureId& id : f.shadingPyramid) {
            write(pass, id);
        }
    }
    {
        auto pass = add("fsr3_shading", pipelines.fsr3.shading,
                        {((frameExtent.width / 2) + 7) / 8, ((frameExtent.height / 2) + 7) / 8},
                        [this](const rg::PassContext& c, Slots& s) {
                            for (std::size_t i = 0; i < s.shadingPyramid.size(); ++i) {
                                s.shadingPyramid.at(i) =
                                    sampledSlot(c, ids.fsr3.shadingPyramid.at(i));
                            }
                            s.shadingChange = storageSlot(c, ids.fsr3.shadingChange);
                        });
        for (const rg::TextureId id : f.shadingPyramid) {
            sample(pass, id);
        }
        write(pass, f.shadingChange);
    }
    {
        auto pass = add("fsr3_reactivity", pipelines.fsr3.reactivity, groups,
                        [this, depthAddress](const rg::PassContext& c, Slots& s) {
                            s.reconstructedDepth = depthAddress(c);
                            s.reactive = storageSlot(c, ids.reactive);
                            s.dilatedMotion = storageSlot(c, ids.fsr3.dilatedMotion);
                            s.dilatedDepth = storageSlot(c, ids.fsr3.dilatedDepth);
                            s.shadingChange = sampledSlot(c, ids.fsr3.shadingChange);
                            s.luma = sampledSlot(c, ids.fsr3.next[kFsr3Luma]);
                            s.accumulationIn = sampledSlot(c, ids.fsr3.previous[kFsr3Accumulation]);
                            s.accumulationOut = storageSlot(c, ids.fsr3.next[kFsr3Accumulation]);
                            s.dilatedReactive = storageSlot(c, ids.fsr3.dilatedReactive);
                            s.newLocks = storageSlot(c, ids.fsr3.newLocks);
                        });
        pass.read(f.reconstructedDepth, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId id : {ids.reactive, f.dilatedMotion, f.dilatedDepth}) {
            read(pass, id);
        }
        for (const rg::TextureId id :
             {f.shadingChange, f.next[kFsr3Luma], f.previous[kFsr3Accumulation]}) {
            sample(pass, id);
        }
        for (rg::TextureId* id : {&f.next[kFsr3Accumulation], &f.dilatedReactive, &f.newLocks}) {
            write(pass, *id);
        }
    }
    {
        auto pass = add("fsr3_instability", pipelines.fsr3.instability, groups,
                        [this](const rg::PassContext& c, Slots& s) {
                            s.dilatedReactive = sampledSlot(c, ids.fsr3.dilatedReactive);
                            s.dilatedMotion = storageSlot(c, ids.fsr3.dilatedMotion);
                            s.farthestDepthHalf = sampledSlot(c, ids.fsr3.farthestDepthHalf);
                            s.luma = sampledSlot(c, ids.fsr3.next[kFsr3Luma]);
                            s.lumaHistoryIn = sampledSlot(c, ids.fsr3.previous[kFsr3LumaHistory]);
                            s.lumaHistoryOut = storageSlot(c, ids.fsr3.next[kFsr3LumaHistory]);
                            s.lumaInstability = storageSlot(c, ids.fsr3.lumaInstability);
                        });
        read(pass, f.dilatedMotion);
        for (const rg::TextureId id : {f.dilatedReactive, f.farthestDepthHalf, f.next[kFsr3Luma],
                                       f.previous[kFsr3LumaHistory]}) {
            sample(pass, id);
        }
        write(pass, f.next[kFsr3LumaHistory]);
        write(pass, f.lumaInstability);
    }
    {
        auto pass = add("fsr3_accumulate", pipelines.fsr3.accumulate, nativeGroups,
                        [this](const rg::PassContext& c, Slots& s) {
                            s.radiance = storageSlot(c, ids.radiance);
                            s.dilatedMotion = storageSlot(c, ids.fsr3.dilatedMotion);
                            s.newLocks = storageSlot(c, ids.fsr3.newLocks);
                            s.dilatedReactive = sampledSlot(c, ids.fsr3.dilatedReactive);
                            s.farthestDepthHalf = sampledSlot(c, ids.fsr3.farthestDepthHalf);
                            s.luma = sampledSlot(c, ids.fsr3.next[kFsr3Luma]);
                            s.lumaInstability = sampledSlot(c, ids.fsr3.lumaInstability);
                            s.historyIn = sampledSlot(c, ids.taauHistoryIn);
                            s.historyOut = storageSlot(c, ids.taauHistoryOut);
                            s.output = storageSlot(c, ids.output);
                        });
        for (const rg::TextureId id : {ids.radiance, f.dilatedMotion}) {
            read(pass, id);
        }
        for (const rg::TextureId id : {f.dilatedReactive, f.farthestDepthHalf, f.next[kFsr3Luma],
                                       f.lumaInstability, ids.taauHistoryIn}) {
            sample(pass, id);
        }
        // The pass ends by zeroing the locks it consumed.
        f.newLocks = pass.write(f.newLocks, rg::Access::StorageWrite, kCompute);
        write(pass, ids.taauHistoryOut);
        write(pass, ids.output);
    }
    for (std::size_t i = 0; i < kFsr3TextureCount; ++i) {
        graph.exportTexture(f.previous.at(i), kSampled);
        graph.exportTexture(f.next.at(i), kSampled);
    }
}

} // namespace kagami::renderer
