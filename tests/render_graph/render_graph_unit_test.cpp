// SPDX-License-Identifier: Apache-2.0
// CPU plan tests for the render graph (no GPU): docs/render_graph.md §Tests.

#include <kagami/render_graph/render_graph.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <ostream>
#include <vector>

namespace rg = kagami::rg;
namespace rhi = kagami::rhi;
using rhi::PipelineStage;
using rhi::QueueType;
using rhi::TextureLayout;

namespace {

constexpr std::uint64_t kPage = 4096;

/// Sizes like a real device: textures in 4 KiB pages, buffers in 256-byte units.
class FakeOracle final : public rg::MemoryOracle {
public:
    [[nodiscard]] kagami::Result<rhi::MemoryRequirements>
    requirements(const rhi::TextureDesc& desc) const override {
        const std::uint64_t bytes =
            std::uint64_t{desc.width} * desc.height * rhi::bytesPerTexel(desc.format);
        return rhi::MemoryRequirements{
            .size = (bytes + kPage - 1) / kPage * kPage, .alignment = kPage, .memoryTypeBits = 0x7};
    }
    [[nodiscard]] kagami::Result<rhi::MemoryRequirements>
    requirements(const rhi::BufferDesc& desc) const override {
        return rhi::MemoryRequirements{
            .size = (desc.size + 255) / 256 * 256, .alignment = 256, .memoryTypeBits = 0x3};
    }
    [[nodiscard]] std::uint64_t bufferImageGranularity() const override { return kGranularity; }

    static constexpr std::uint64_t kGranularity = 1024;
};

const auto kNoop = [](rg::PassContext&) {};

rhi::TextureDesc colorTarget(std::string_view name) {
    return rhi::TextureDesc{.width = 64,
                            .height = 64,
                            .format = rhi::Format::Rgba8Unorm,
                            .usage =
                                rhi::TextureUsage::ColorAttachment | rhi::TextureUsage::Sampled,
                            .debugName = name};
}

void compile(rg::RenderGraph& graph) {
    const FakeOracle oracle;
    const auto result = graph.compile(oracle);
    REQUIRE(result.has_value());
}

const rg::PlannedPass& plannedPass(const rg::Plan& plan, std::uint32_t declared) {
    const auto it = std::ranges::find(plan.passes, declared, &rg::PlannedPass::pass);
    REQUIRE(it != plan.passes.end());
    return *it;
}

std::vector<rg::PlannedBarrier> barriersFor(std::span<const rg::PlannedBarrier> barriers,
                                            std::uint32_t resource) {
    std::vector<rg::PlannedBarrier> result;
    for (const rg::PlannedBarrier& barrier : barriers) {
        if (barrier.resource == resource) {
            result.push_back(barrier);
        }
    }
    return result;
}

rg::BufferId importedReadback(rg::RenderGraph& graph) {
    return graph.importBuffer(rhi::BufferHandle::fromParts(1, 1), rg::ImportDesc{.name = "out"});
}

} // namespace

TEST_CASE("diamond dependencies keep declaration order and derive read barriers") {
    rg::RenderGraph graph;
    auto t = graph.createTexture(colorTarget("t"));
    auto u = graph.createTexture(colorTarget("u"));
    auto out = importedReadback(graph);
    {
        auto a = graph.addPass("a", QueueType::Graphics, kNoop);
        t = a.write(t, rg::Access::ColorAttachmentWrite);
    }
    {
        auto b = graph.addPass("b", QueueType::Graphics, kNoop);
        b.read(t, rg::Access::SampledRead, rg::ShaderStages::Fragment);
        u = b.write(u, rg::Access::ColorAttachmentWrite);
    }
    {
        auto c = graph.addPass("c", QueueType::Graphics, kNoop);
        c.read(t, rg::Access::SampledRead, rg::ShaderStages::Compute);
        out = c.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    {
        auto d = graph.addPass("d", QueueType::Graphics, kNoop);
        d.read(u, rg::Access::SampledRead, rg::ShaderStages::Compute);
        out = d.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    REQUIRE(plan.batches.size() == 1);
    CHECK(plan.batches[0].passCount == 4);
    for (std::uint32_t i = 0; i < 4; ++i) {
        CHECK(plan.passes[i].pass == i);
    }

    const auto beforeA = barriersFor(plan.barriersBefore(plannedPass(plan, 0)), t.index);
    REQUIRE(beforeA.size() == 1);
    CHECK((beforeA[0].oldLayout == TextureLayout::Undefined));
    CHECK((beforeA[0].newLayout == TextureLayout::ColorAttachment));

    const auto beforeB = barriersFor(plan.barriersBefore(plannedPass(plan, 1)), t.index);
    REQUIRE(beforeB.size() == 1);
    CHECK((beforeB[0].src.stages == PipelineStage::ColorAttachmentOutput));
    CHECK((beforeB[0].dst.stages == PipelineStage::FragmentShader));
    CHECK((beforeB[0].newLayout == TextureLayout::ShaderReadOnly));

    // Second reader in another stage: no layout change, but its stage must still be covered.
    const auto beforeC = barriersFor(plan.barriersBefore(plannedPass(plan, 2)), t.index);
    REQUIRE(beforeC.size() == 1);
    CHECK((beforeC[0].oldLayout == TextureLayout::ShaderReadOnly));
    CHECK((beforeC[0].newLayout == TextureLayout::ShaderReadOnly));
    CHECK((beforeC[0].dst.stages == PipelineStage::ComputeShader));

    // Write after write on `out`: d waits for c's compute write.
    const auto beforeD = barriersFor(plan.barriersBefore(plannedPass(plan, 3)), out.index);
    REQUIRE(beforeD.size() == 1);
    CHECK((beforeD[0].src.stages == PipelineStage::ComputeShader));
    CHECK((beforeD[0].src.access & rhi::Access::ShaderStorageWrite) ==
          rhi::Access::ShaderStorageWrite);

    // The HostRead export ends the batch, where no pass waits for it.
    const auto afterD = barriersFor(plan.trailing(plan.batches[0]), out.index);
    REQUIRE(afterD.size() == 1);
    CHECK((afterD[0].dst.stages == PipelineStage::Host));
}

TEST_CASE("passes without consumers are culled with their transients") {
    rg::RenderGraph graph;
    auto kept = graph.createTexture(colorTarget("kept"));
    auto deadA = graph.createTexture(colorTarget("dead_a"));
    auto deadB = graph.createTexture(colorTarget("dead_b"));
    auto out = importedReadback(graph);
    {
        auto p = graph.addPass("dead_producer", QueueType::Graphics, kNoop);
        deadA = p.write(deadA, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("dead_consumer", QueueType::Graphics, kNoop);
        p.read(deadA, rg::Access::SampledRead, rg::ShaderStages::Fragment);
        deadB = p.write(deadB, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("live_producer", QueueType::Graphics, kNoop);
        kept = p.write(kept, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("live_consumer", QueueType::Graphics, kNoop);
        p.read(kept, rg::Access::SampledRead, rg::ShaderStages::Compute);
        out = p.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    {
        auto p = graph.addPass("side_effect", QueueType::AsyncCompute, kNoop);
        p.sideEffect();
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    CHECK_FALSE(plan.livePasses[0]);
    CHECK_FALSE(plan.livePasses[1]);
    CHECK(plan.livePasses[2]);
    CHECK(plan.livePasses[3]);
    CHECK(plan.livePasses[4]);
    CHECK(plan.passes.size() == 3);
    REQUIRE(plan.transients.size() == 1);
    CHECK(plan.transients[0].resource == kept.index);
}

TEST_CASE("cross-queue producer and consumer get ownership halves and a timeline wait") {
    rg::RenderGraph graph;
    auto shared = graph.createBuffer(
        rhi::BufferDesc{.size = 1000, .usage = rhi::BufferUsage::Storage, .debugName = "shared"});
    auto out = importedReadback(graph);
    {
        auto p = graph.addPass("compute_producer", QueueType::AsyncCompute, kNoop);
        shared = p.write(shared, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    {
        auto p = graph.addPass("graphics_consumer", QueueType::Graphics, kNoop);
        p.read(shared, rg::Access::StorageRead, rg::ShaderStages::Fragment);
        out = p.write(out, rg::Access::StorageWrite, rg::ShaderStages::Fragment);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    REQUIRE(plan.batches.size() == 2);
    CHECK((plan.batches[0].queue == QueueType::AsyncCompute));
    CHECK((plan.batches[1].queue == QueueType::Graphics));
    CHECK(plan.batches[1].waits[static_cast<std::size_t>(QueueType::AsyncCompute)] == 0);
    CHECK(plan.batches[0].waits[static_cast<std::size_t>(QueueType::Graphics)] ==
          rg::kInvalidIndex);

    const auto release = barriersFor(plan.releasesAfter(plannedPass(plan, 0)), shared.index);
    const auto acquire = barriersFor(plan.barriersBefore(plannedPass(plan, 1)), shared.index);
    REQUIRE(release.size() == 1);
    REQUIRE(acquire.size() == 1);
    for (const rg::PlannedBarrier* barrier : {release.data(), acquire.data()}) {
        CHECK((barrier->srcQueue == QueueType::AsyncCompute));
        CHECK((barrier->dstQueue == QueueType::Graphics));
        CHECK((barrier->src.stages == PipelineStage::ComputeShader));
        CHECK((barrier->dst.stages == PipelineStage::FragmentShader));
    }
    // Used on two queues: never aliased, so it gets a private range.
    REQUIRE(plan.transients.size() == 1);
    CHECK(plan.blockBytes == 1024);
}

TEST_CASE("a batch only waits on batches submitted before it") {
    rg::RenderGraph graph;
    auto a = graph.createBuffer(
        rhi::BufferDesc{.size = 256, .usage = rhi::BufferUsage::Storage, .debugName = "a"});
    auto b = graph.createBuffer(
        rhi::BufferDesc{.size = 256, .usage = rhi::BufferUsage::Storage, .debugName = "b"});
    auto out = importedReadback(graph);
    {
        auto p = graph.addPass("g0", QueueType::Graphics, kNoop);
        a = p.write(a, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    {
        auto p = graph.addPass("c0", QueueType::AsyncCompute, kNoop);
        p.read(a, rg::Access::StorageRead, rg::ShaderStages::Compute);
        b = p.write(b, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    {
        auto p = graph.addPass("g1_independent", QueueType::Graphics, kNoop);
        p.sideEffect();
    }
    {
        auto p = graph.addPass("g2", QueueType::Graphics, kNoop);
        p.read(b, rg::Access::StorageRead, rg::ShaderStages::Compute);
        out = p.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    // g0 | c0 | g1 g2 would make g1 wait on c0; the graph keeps g1 in the batch before the wait.
    REQUIRE(plan.batches.size() == 4);
    for (std::uint32_t i = 0; i < plan.batches.size(); ++i) {
        for (const std::uint32_t waited : plan.batches[i].waits) {
            CHECK((waited == rg::kInvalidIndex || waited < i));
        }
    }
    const rg::PlannedBatch& last = plan.batches.back();
    CHECK(last.passCount == 1);
    CHECK(plan.passes[last.firstPass].pass == 3);
    CHECK(last.waits[static_cast<std::size_t>(QueueType::AsyncCompute)] != rg::kInvalidIndex);
}

TEST_CASE("work recorded before a wait is submitted before the batch waited for") {
    rg::RenderGraph graph;
    auto b = graph.createBuffer(
        rhi::BufferDesc{.size = 256, .usage = rhi::BufferUsage::Storage, .debugName = "b"});
    auto out = importedReadback(graph);
    {
        auto p = graph.addPass("c0", QueueType::AsyncCompute, kNoop);
        b = p.write(b, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    {
        auto p = graph.addPass("g0_independent", QueueType::Graphics, kNoop);
        p.sideEffect();
    }
    {
        auto p = graph.addPass("g1", QueueType::Graphics, kNoop);
        p.read(b, rg::Access::StorageRead, rg::ShaderStages::Compute);
        out = p.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    REQUIRE(plan.batches.size() == 3);
    CHECK(plan.passes[plan.batches[0].firstPass].pass == 1);
    CHECK(plan.passes[plan.batches[1].firstPass].pass == 0);
    CHECK(plan.passes[plan.batches[2].firstPass].pass == 2);
    CHECK(plan.batches[2].waits[static_cast<std::size_t>(QueueType::AsyncCompute)] == 1);
}

TEST_CASE("transients with disjoint lifetimes on one queue share memory") {
    rg::RenderGraph graph;
    auto t1 = graph.createTexture(colorTarget("t1"));
    auto t2 = graph.createTexture(colorTarget("t2"));
    auto t3 = graph.createTexture(colorTarget("t3"));
    auto out = importedReadback(graph);
    {
        auto p = graph.addPass("p1", QueueType::Graphics, kNoop);
        t1 = p.write(t1, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("p2", QueueType::Graphics, kNoop);
        p.read(t1, rg::Access::SampledRead, rg::ShaderStages::Fragment);
        t2 = p.write(t2, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("p3", QueueType::Graphics, kNoop);
        p.read(t2, rg::Access::SampledRead, rg::ShaderStages::Fragment);
        t3 = p.write(t3, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("p4", QueueType::Graphics, kNoop);
        p.read(t3, rg::Access::SampledRead, rg::ShaderStages::Compute);
        out = p.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    REQUIRE(plan.transients.size() == 3);
    const auto placement = [&](rg::TextureId id) {
        return *std::ranges::find(plan.transients, id.index, &rg::TransientPlacement::resource);
    };
    const std::uint64_t size = placement(t1).size;
    CHECK(plan.transientBytes == 3 * size);
    CHECK(plan.blockBytes == 2 * size);
    CHECK(placement(t3).offset == placement(t1).offset);
    CHECK(placement(t2).offset != placement(t1).offset);
    CHECK(plan.memoryTypeBits == 0x7);

    // t3's first use depends on t1's last access (sampled in p2's fragment stage).
    const auto beforeP3 = barriersFor(plan.barriersBefore(plannedPass(plan, 2)), t3.index);
    const auto global =
        std::ranges::find(beforeP3, rg::PlannedBarrier::Kind::Global, &rg::PlannedBarrier::kind);
    REQUIRE(global != beforeP3.end());
    CHECK((global->src.stages & PipelineStage::FragmentShader) == PipelineStage::FragmentShader);
    const auto layout =
        std::ranges::find(beforeP3, rg::PlannedBarrier::Kind::Texture, &rg::PlannedBarrier::kind);
    REQUIRE(layout != beforeP3.end());
    CHECK((layout->oldLayout == TextureLayout::Undefined));
    CHECK((layout->src.stages & PipelineStage::FragmentShader) == PipelineStage::FragmentShader);
}

TEST_CASE("exports: presentation, queue hand-over and external waits") {
    rg::RenderGraph graph;
    auto image = graph.importSwapchainImage(rhi::SwapchainHandle::fromParts(0, 1),
                                            rhi::TextureHandle::fromParts(7, 1));
    auto history = graph.importTexture(
        rhi::TextureHandle::fromParts(8, 1),
        rg::ImportDesc{.state = {.access = rg::Access::SampledRead,
                                 .stages = rg::ShaderStages::Fragment,
                                 .queue = QueueType::Graphics},
                       .wait = rhi::SyncPoint{.queue = QueueType::AsyncCompute, .value = 42},
                       .name = "history"});
    {
        auto p = graph.addPass("compose", QueueType::Graphics, kNoop);
        p.read(history, rg::Access::SampledRead, rg::ShaderStages::Fragment);
        image = p.write(image, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("history_update", QueueType::Graphics, kNoop);
        history = p.write(history, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    graph.exportTexture(image, {.access = rg::Access::Present, .queue = QueueType::Graphics});
    graph.exportTexture(history, {.access = rg::Access::SampledRead,
                                  .stages = rg::ShaderStages::Compute,
                                  .queue = QueueType::AsyncCompute});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    REQUIRE(plan.batches.size() == 2);
    const rg::PlannedBatch& graphics = plan.batches[0];
    CHECK(graphics.presents);
    REQUIRE(graphics.externalWaitCount == 1);
    CHECK(plan.externalWaits[graphics.firstExternalWait].value == 42);

    // Same-layout read of the imported history needs no barrier (already visible).
    CHECK(barriersFor(plan.barriersBefore(plannedPass(plan, 0)), history.index).empty());
    const auto acquire = barriersFor(plan.barriersBefore(plannedPass(plan, 0)), image.index);
    REQUIRE(acquire.size() == 1);
    CHECK((acquire[0].src.stages == PipelineStage::ColorAttachmentOutput));
    CHECK((acquire[0].dst.stages == PipelineStage::ColorAttachmentOutput));
    CHECK((acquire[0].oldLayout == TextureLayout::Undefined));
    CHECK((acquire[0].newLayout == TextureLayout::ColorAttachment));
    const auto present = barriersFor(plan.trailing(graphics), image.index);
    REQUIRE(present.size() == 1);
    CHECK((present[0].oldLayout == TextureLayout::ColorAttachment));
    CHECK((present[0].newLayout == TextureLayout::Present));

    // The history moves to the async-compute queue: release after its writer, acquire in a
    // trailing barrier of an async-compute batch that waits on the graphics batch.
    const auto release = barriersFor(plan.releasesAfter(plannedPass(plan, 1)), history.index);
    REQUIRE(release.size() == 1);
    CHECK((release[0].dstQueue == QueueType::AsyncCompute));
    CHECK((release[0].newLayout == TextureLayout::ShaderReadOnly));
    const rg::PlannedBatch& compute = plan.batches[1];
    CHECK((compute.queue == QueueType::AsyncCompute));
    CHECK(compute.waits[static_cast<std::size_t>(QueueType::Graphics)] == 0);
    REQUIRE(compute.trailingCount == 1);
    CHECK((plan.trailing(compute)[0].srcQueue == QueueType::Graphics));
}

TEST_CASE("a concurrent acceleration structure changes queue with a wait and no foreign stages") {
    rg::RenderGraph graph;
    auto tlas = graph.importAccelerationStructure(rhi::AccelerationStructureHandle::fromParts(3, 1),
                                                  rg::ImportDesc{.name = "tlas"});
    {
        auto p = graph.addPass("trace_fragment", QueueType::Graphics, kNoop);
        p.read(tlas, rg::Access::AccelerationStructureRead, rg::ShaderStages::Fragment);
        p.sideEffect();
    }
    {
        auto p = graph.addPass("refit", QueueType::AsyncCompute, kNoop);
        tlas = p.write(tlas, rg::Access::AccelerationStructureWrite);
    }
    graph.exportAccelerationStructure(tlas, {.access = rg::Access::AccelerationStructureRead,
                                             .stages = rg::ShaderStages::Compute,
                                             .queue = QueueType::AsyncCompute});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    REQUIRE(plan.batches.size() == 2);
    CHECK(plan.batches[1].waits[static_cast<std::size_t>(QueueType::Graphics)] == 0);
    // The timeline wait orders the hand-over; no barrier on the compute queue may name the
    // graphics queue's fragment stage, and none is needed.
    for (const rg::PlannedBarrier& barrier : plan.barriers) {
        CHECK((barrier.src.stages & PipelineStage::FragmentShader) == PipelineStage::None);
    }
}

TEST_CASE("StorageShared passes run at the same time; what follows waits for all of them") {
    rg::RenderGraph graph;
    auto cache = graph.createBuffer(
        rhi::BufferDesc{.size = 1024, .usage = rhi::BufferUsage::Storage, .debugName = "cache"});
    auto out = importedReadback(graph);
    const auto share = [&](std::string_view name) {
        auto p = graph.addPass(name, QueueType::Graphics, kNoop);
        cache = p.write(cache, rg::Access::StorageShared, rg::ShaderStages::Compute);
    };
    {
        auto p = graph.addPass("clear", QueueType::Graphics, kNoop);
        cache = p.write(cache, rg::Access::TransferDst);
    }
    share("train");
    share("trace");
    {
        auto p = graph.addPass("resolve", QueueType::Graphics, kNoop);
        p.read(cache, rg::Access::StorageRead, rg::ShaderStages::Compute);
        out = p.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    CHECK(barriersFor(plan.barriersBefore(plannedPass(plan, 1)), cache.index).size() == 1);
    CHECK(barriersFor(plan.barriersBefore(plannedPass(plan, 2)), cache.index).empty());
    const auto after = barriersFor(plan.barriersBefore(plannedPass(plan, 3)), cache.index);
    REQUIRE(after.size() == 1);
    CHECK((after[0].src.stages == PipelineStage::ComputeShader));
    CHECK((after[0].src.access & rhi::Access::ShaderStorageWrite) ==
          rhi::Access::ShaderStorageWrite);
}

TEST_CASE("queues that share a concurrent buffer wait for the epoch before, not for each other") {
    rg::RenderGraph graph;
    auto cache = graph.createBuffer(rhi::BufferDesc{.size = 1024,
                                                    .usage = rhi::BufferUsage::Storage,
                                                    .debugName = "cache",
                                                    .concurrent = true});
    auto out = importedReadback(graph);
    {
        auto p = graph.addPass("clear", QueueType::Graphics, kNoop);
        cache = p.write(cache, rg::Access::TransferDst);
    }
    {
        auto p = graph.addPass("glass", QueueType::AsyncCompute, kNoop);
        cache = p.write(cache, rg::Access::StorageShared, rg::ShaderStages::Compute);
    }
    {
        auto p = graph.addPass("train", QueueType::Graphics, kNoop);
        cache = p.write(cache, rg::Access::StorageShared, rg::ShaderStages::Compute);
    }
    {
        auto p = graph.addPass("resolve", QueueType::Graphics, kNoop);
        p.read(cache, rg::Access::StorageRead, rg::ShaderStages::Compute);
        out = p.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    const auto batchOf = [&](std::uint32_t declared) {
        for (std::uint32_t b = 0; b < plan.batches.size(); ++b) {
            for (std::uint32_t i = 0; i < plan.batches[b].passCount; ++i) {
                if (plan.passes[plan.batches[b].firstPass + i].pass == declared) {
                    return b;
                }
            }
        }
        FAIL("the pass is not planned");
        return 0U;
    };
    const auto waits = [&](std::uint32_t declared, QueueType queue) {
        return plan.batches[batchOf(declared)].waits[static_cast<std::size_t>(queue)];
    };
    CHECK(waits(1, QueueType::Graphics) == batchOf(0));
    CHECK(waits(2, QueueType::AsyncCompute) != batchOf(1));
    CHECK(waits(3, QueueType::AsyncCompute) == batchOf(1));
    // No barrier moves the buffer between queue families.
    for (const rg::PlannedBarrier& barrier : plan.barriers) {
        CHECK((barrier.srcQueue == barrier.dstQueue));
    }
}

TEST_CASE("a texture placed over a write-only predecessor orders its transition after the write") {
    rg::RenderGraph graph;
    auto scratch = graph.createTexture(colorTarget("scratch"));
    auto target = graph.createTexture(colorTarget("target"));
    auto out = importedReadback(graph);
    {
        auto p = graph.addPass("write_only", QueueType::Graphics, kNoop);
        scratch = p.write(scratch, rg::Access::ColorAttachmentWrite);
        p.sideEffect();
    }
    {
        auto p = graph.addPass("draw", QueueType::Graphics, kNoop);
        target = p.write(target, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("copy", QueueType::Graphics, kNoop);
        p.read(target, rg::Access::TransferSrc);
        out = p.write(out, rg::Access::TransferDst);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    REQUIRE(plan.transients.size() == 2);
    CHECK(plan.transients[0].offset == plan.transients[1].offset);
    const auto beforeDraw = barriersFor(plan.barriersBefore(plannedPass(plan, 1)), target.index);
    const auto layout =
        std::ranges::find(beforeDraw, rg::PlannedBarrier::Kind::Texture, &rg::PlannedBarrier::kind);
    REQUIRE(layout != beforeDraw.end());
    CHECK((layout->oldLayout == TextureLayout::Undefined));
    CHECK((layout->src.stages & PipelineStage::ColorAttachmentOutput) ==
          PipelineStage::ColorAttachmentOutput);
    CHECK((layout->src.access & rhi::Access::ColorAttachmentWrite) ==
          rhi::Access::ColorAttachmentWrite);
}

TEST_CASE("buffers and textures never share a bufferImageGranularity page") {
    rg::RenderGraph graph;
    auto buffer = graph.createBuffer(
        rhi::BufferDesc{.size = 100, .usage = rhi::BufferUsage::Storage, .debugName = "small"});
    auto texture = graph.createTexture(colorTarget("texture"));
    auto out = importedReadback(graph);
    {
        auto p = graph.addPass("produce", QueueType::Graphics, kNoop);
        buffer = p.write(buffer, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        texture = p.write(texture, rg::Access::ColorAttachmentWrite);
    }
    {
        auto p = graph.addPass("consume", QueueType::Graphics, kNoop);
        p.read(buffer, rg::Access::StorageRead, rg::ShaderStages::Compute);
        p.read(texture, rg::Access::SampledRead, rg::ShaderStages::Compute);
        out = p.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    graph.exportBuffer(out, {.access = rg::Access::HostRead, .queue = QueueType::Graphics});
    compile(graph);
    const rg::Plan& plan = graph.plan();

    REQUIRE(plan.transients.size() == 2);
    const auto placement = [&](std::uint32_t resource) {
        return *std::ranges::find(plan.transients, resource, &rg::TransientPlacement::resource);
    };
    const rg::TransientPlacement b = placement(buffer.index);
    const rg::TransientPlacement t = placement(texture.index);
    CHECK(b.offset == 0);
    CHECK(t.offset % kPage == 0);
    CHECK(t.offset / FakeOracle::kGranularity > (b.offset + b.size - 1) / FakeOracle::kGranularity);
    CHECK(plan.memoryTypeBits == 0x3);
}

TEST_CASE("an upload published to every shader stage reaches mesh and fragment consumers") {
    // The renderer's bindless image publication (#96 A03): images are sampled from Compute,
    // masked VisBuffer and particle Fragment shaders, and particle Mesh shading (light profiles
    // and gobos). The transfer-to-sampled barrier must name every one of those stages.
    constexpr auto kAllShaders = rg::ShaderStages::Task | rg::ShaderStages::Mesh |
                                 rg::ShaderStages::Fragment | rg::ShaderStages::Compute;
    const auto published = [](rg::RenderGraph& graph, rg::TextureId image) {
        auto pass = graph.addPass("publish_uploads", QueueType::Graphics, kNoop);
        pass.sideEffect();
        pass.read(image, rg::Access::SampledRead, kAllShaders);
        graph.exportTexture(image, {.access = rg::Access::SampledRead, .stages = kAllShaders});
    };
    rg::RenderGraph graph;
    auto image =
        graph.importTexture(rhi::TextureHandle::fromParts(3, 1), rg::ImportDesc{.name = "image"});
    {
        auto p = graph.addPass("upload", QueueType::Graphics, kNoop);
        image = p.write(image, rg::Access::TransferDst);
    }
    published(graph, image);
    compile(graph);
    {
        const rg::Plan& plan = graph.plan();
        const auto toSampled = barriersFor(plan.barriersBefore(plannedPass(plan, 1)), image.index);
        REQUIRE(toSampled.size() == 1);
        CHECK((toSampled[0].newLayout == TextureLayout::ShaderReadOnly));
        for (const auto stage : {PipelineStage::TaskShader, PipelineStage::MeshShader,
                                 PipelineStage::FragmentShader, PipelineStage::ComputeShader}) {
            CAPTURE(static_cast<int>(stage));
            CHECK(hasAny(toSampled[0].dst.stages, stage));
        }
        CHECK(hasAny(toSampled[0].dst.access, rhi::Access::ShaderSampledRead));
    }

    // The next frame: a particle-only pass samples the published image from Mesh and Fragment.
    graph.reset();
    const auto next = graph.importTexture(
        rhi::TextureHandle::fromParts(3, 1),
        rg::ImportDesc{.state = {.access = rg::Access::SampledRead, .stages = kAllShaders},
                       .name = "image"});
    {
        auto p = graph.addPass("translucent", QueueType::Graphics, kNoop);
        p.sideEffect();
        p.read(next, rg::Access::SampledRead, rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
    }
    compile(graph);
    const rg::Plan& plan = graph.plan();
    CHECK(barriersFor(plan.barriersBefore(plannedPass(plan, 0)), next.index).empty());
}

TEST_CASE("a large pass may reuse resources from earlier passes and frames") {
    constexpr std::uint32_t kCount = 16'384;
    rg::RenderGraph graph;
    const auto importStructure = [&graph](std::uint32_t i) {
        return graph.importAccelerationStructure(
            rhi::AccelerationStructureHandle::fromParts(i, 1),
            rg::ImportDesc{.state = {.access = rg::Access::AccelerationStructureRead,
                                     .stages = rg::ShaderStages::Compute}});
    };

    std::vector<rg::AccelerationStructureId> structures;
    structures.reserve(kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        structures.push_back(importStructure(i));
    }

    auto build = graph.addPass("build", QueueType::Graphics, kNoop);
    structures.front() = build.write(structures.front(), rg::Access::AccelerationStructureWrite);

    auto trace = graph.addPass("trace", QueueType::Graphics, kNoop);
    trace.sideEffect();
    for (const auto structure : structures) {
        trace.read(structure, rg::Access::AccelerationStructureRead, rg::ShaderStages::Compute);
    }

    compile(graph);
    const auto& plan = graph.plan();
    REQUIRE(plan.passes.size() == 2);
    CHECK(barriersFor(plan.barriersBefore(plannedPass(plan, 1)), structures.front().index).size() ==
          1);

    // Pass and resource indices restart at zero; the declaration marker must not survive reset.
    graph.reset();
    const auto next = importStructure(0);
    graph.addPass("setup", QueueType::Graphics, kNoop).sideEffect();
    auto nextTrace = graph.addPass("trace", QueueType::Graphics, kNoop);
    nextTrace.sideEffect();
    nextTrace.read(next, rg::Access::AccelerationStructureRead, rg::ShaderStages::Compute);
    compile(graph);
    CHECK(graph.plan().passes.size() == 2);
}

TEST_CASE("pass callbacks are stored inline") {
    int calls = 0;
    int* counter = &calls;
    const rg::PassCallback callback([counter](rg::PassContext&) { ++*counter; });
    CHECK(static_cast<bool>(callback));
    CHECK_FALSE(static_cast<bool>(rg::PassCallback{}));
    static_assert(sizeof(rg::PassCallback) <= rg::PassCallback::kCapacity + (2 * sizeof(void*)));
}
