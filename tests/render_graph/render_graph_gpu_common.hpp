// SPDX-License-Identifier: Apache-2.0
#pragma once

// Helpers shared by the headless render-graph GPU test translation units.

#include "gpu_test_support.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <cstdint>
#include <string_view>

namespace kagami::test {

constexpr std::uint32_t checksum(std::uint32_t value) {
    return (value * 3U) + 1U;
}

/// A pass computing output[i] = input[i] * 3 + 1 over `count` elements.
inline rg::BufferId addChecksum(rg::RenderGraph& graph, std::string_view name, rhi::QueueType queue,
                                rhi::PipelineHandle pipeline, rg::BufferId input,
                                rg::BufferId output, std::uint32_t count) {
    auto pass = graph.addPass(name, queue, [=](rg::PassContext& context) {
        const BufferChecksumParams params{
            .input = context.device().bufferAddress(context.buffer(input)),
            .output = context.device().bufferAddress(context.buffer(output)),
            .count = count,
            .padding = 0};
        context.commands().bindPipeline(pipeline);
        context.commands().pushConstants(params);
        context.commands().dispatch(count / 64, 1, 1);
    });
    pass.read(input, rg::Access::StorageRead, rg::ShaderStages::Compute);
    return pass.write(output, rg::Access::StorageWrite, rg::ShaderStages::Compute);
}

inline rhi::BufferDesc storageBuffer(std::uint32_t count, std::string_view name) {
    return rhi::BufferDesc{.size = std::uint64_t{count} * sizeof(std::uint32_t),
                           .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc |
                                    rhi::BufferUsage::TransferDst,
                           .debugName = name};
}

} // namespace kagami::test
