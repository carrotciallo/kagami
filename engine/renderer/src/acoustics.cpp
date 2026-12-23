// SPDX-License-Identifier: Apache-2.0
// Ray-traced acoustics (docs/audio.md §7). shaders/acoustics.slang writes one record per ray and
// path vertex into the frame slot's host-readable buffer. When the slot comes around again
// (beginFrame has waited for it), the CPU sums them up per source and over time.

#include "acoustics.hpp"

#include "renderer_impl.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <utility>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr std::uint32_t kDirectSamples = gpu::kMaxAcousticSources * gpu::kAcousticPoints;
constexpr std::uint32_t kPathSamples = gpu::kAcousticPaths * gpu::kAcousticBounces;
static_assert(gpu::kAcousticSamples == kDirectSamples + kPathSamples);
constexpr std::uint64_t kSampleBytes =
    std::uint64_t{gpu::kAcousticSamples} * sizeof(gpu::AcousticSample);
constexpr std::uint64_t kPathBytes = std::uint64_t{gpu::kAcousticPaths} * sizeof(gpu::AcousticPath);
constexpr std::uint64_t kSourceBytes =
    std::uint64_t{gpu::kMaxAcousticSources} * sizeof(gpu::AcousticSource);
/// Time constant of the averages of what is reflected.
constexpr float kAverageSeconds = 0.3F;

/// Weight of the newest of `frames` values: their mean at first, then an exponential average.
[[nodiscard]] float newestWeight(std::uint32_t frames, float seconds) {
    return std::max(1.0F / static_cast<float>(frames), 1.0F - std::exp(-seconds / kAverageSeconds));
}

[[nodiscard]] float perPath(float energy, float starts) {
    return starts > 0.0F ? energy / starts : 0.0F;
}

[[nodiscard]] BandValues bandGains(std::span<const gpu::AcousticSample> rays) {
    BandValues energy{};
    float count = 0.0F;
    for (const gpu::AcousticSample& ray : rays) {
        if (ray.tag != 0) {
            energy[0] += ray.energy.x;
            energy[1] += ray.energy.y;
            energy[2] += ray.energy.z;
            count += 1.0F;
        }
    }
    // The ray at the centre always counts.
    std::ranges::transform(energy, energy.begin(), [&](float e) { return std::sqrt(e / count); });
    return energy;
}

[[nodiscard]] Result<void> ensureBuffer(rhi::Device& device, rhi::BufferHandle& buffer,
                                        const rhi::BufferDesc& desc) {
    if (buffer.isValid()) {
        return {};
    }
    auto created = device.createBuffer(desc);
    if (!created) {
        return std::unexpected(created.error());
    }
    buffer = *created;
    return {};
}

} // namespace

void detail::AcousticState::reset() {
    ++generation;
    sourceAverages.clear();
    reflected = {};
    starts = 0.0F;
    frames = 0;
    result = {};
}

void detail::AcousticState::accumulate(
    std::span<const gpu::AcousticSample, gpu::kAcousticSamples> samples,
    std::span<const AcousticSourceDesc> traced, float seconds) {
    std::array<float, gpu::kMaxAcousticSources> energies{};
    std::array<BandValues, gpu::kAcousticBins> arrived{};
    float started = 0.0F;
    for (const gpu::AcousticSample& sample : samples.subspan<kDirectSamples>()) {
        started += (sample.tag & gpu::kAcousticStart) != 0 ? 1.0F : 0.0F;
        const std::size_t source = sample.tag & 0xFFU;
        const float weight = traced[source].gain * traced[source].gain;
        BandValues& bin = arrived.at((sample.tag & ~gpu::kAcousticStart) >> 8U);
        bin[0] += weight * sample.energy.x;
        bin[1] += weight * sample.energy.y;
        bin[2] += weight * sample.energy.z;
        energies.at(source) += (sample.energy.x + sample.energy.y + sample.energy.z) / 3.0F;
    }

    const float newest = newestWeight(++frames, seconds);
    starts = std::lerp(starts, started, newest);
    auto& reflections = result.reflections.emplace();
    for (std::size_t bin = 0; bin < arrived.size(); ++bin) {
        for (std::size_t band = 0; band < arrived.at(bin).size(); ++band) {
            float& mean = reflected.at(bin).at(band);
            mean = std::lerp(mean, arrived.at(bin).at(band), newest);
            reflections.at(bin).at(band) = perPath(mean, starts);
        }
    }

    const std::vector<SourceAverage> before = std::exchange(sourceAverages, {});
    result.sources.clear();
    for (std::size_t i = 0; i < traced.size(); ++i) {
        const std::uint64_t key = traced[i].key;
        const auto known = std::ranges::find(before, key, &SourceAverage::key);
        SourceAverage next = known != before.end() ? *known : SourceAverage{.key = key};
        const float weight = newestWeight(++next.frames, seconds);
        next.energy = std::lerp(next.energy, energies.at(i), weight);
        next.starts = std::lerp(next.starts, started, weight);
        sourceAverages.push_back(next);
        result.sources.push_back({.key = key,
                                  .bandGains = bandGains(samples.subspan(i * gpu::kAcousticPoints,
                                                                         gpu::kAcousticPoints)),
                                  .reverbSend = std::sqrt(perPath(next.energy, next.starts))});
    }
}

void Renderer::Impl::updateAcoustics(std::uint32_t slotIndex) {
    detail::AcousticState::Slot& slot = acoustics.slots.at(slotIndex);
    // Results of frames before the latest reset describe a scene that is gone.
    if (std::exchange(slot.generation, 0) != acoustics.generation) {
        return;
    }
    std::array<gpu::AcousticSample, gpu::kAcousticSamples> samples{};
    std::memcpy(samples.data(), device->mappedBytes(slot.samples).data(), sizeof(samples));
    acoustics.accumulate(samples, slot.traced, slot.seconds);
}

Result<void> Renderer::Impl::declareAcoustics(const FrameDesc& frame, std::uint32_t slotIndex) {
    if (frame.acousticSources.empty()) {
        return {};
    }
    if (frame.acousticSources.size() > gpu::kMaxAcousticSources) {
        return makeError(ErrorCode::InvalidArgument, "more than kMaxAcousticSources sources");
    }
    detail::AcousticState::Slot& slot = acoustics.slots.at(slotIndex);
    if (auto r = ensureBuffer(*device, slot.sources,
                              {.size = kSourceBytes,
                               .usage = rhi::BufferUsage::Storage,
                               .location = rhi::MemoryLocation::Upload,
                               .category = rhi::MemoryCategory::Staging,
                               .debugName = "acoustic_sources"});
        !r) {
        return r;
    }
    if (auto r = ensureBuffer(*device, slot.samples,
                              {.size = kSampleBytes,
                               .usage = rhi::BufferUsage::Storage,
                               .location = rhi::MemoryLocation::Readback,
                               .category = rhi::MemoryCategory::Staging,
                               .debugName = "acoustic_samples"});
        !r) {
        return r;
    }
    if (auto r = ensureBuffer(*device, acoustics.paths,
                              {.size = kPathBytes,
                               .usage = rhi::BufferUsage::Storage,
                               .category = rhi::MemoryCategory::Geometry,
                               .debugName = "acoustic_paths"});
        !r) {
        return r;
    }
    slot.seconds = frame.deltaSeconds;
    slot.traced.assign(frame.acousticSources.begin(), frame.acousticSources.end());
    std::array<gpu::AcousticSource, gpu::kMaxAcousticSources> records{};
    std::ranges::transform(slot.traced, records.begin(), [&](const AcousticSourceDesc& source) {
        const Vec3 position = toCameraRelative(source.position, frame.camera.position);
        return gpu::AcousticSource{.position = {position.x, position.y, position.z},
                                   .radius = source.radius,
                                   .minDistance = source.minDistance,
                                   .entity = source.entity};
    });
    std::memcpy(device->mappedBytes(slot.sources).data(), records.data(), sizeof(records));

    const Vec3 moved = toCameraRelative(frame.camera.position, acoustics.pathsOrigin);
    slot.origin = frame.camera.position;
    slot.params = {
        .frame = frameAddress,
        .sources = device->bufferAddress(slot.sources),
        .samples = device->bufferAddress(slot.samples),
        .paths = device->bufferAddress(acoustics.paths),
        .moved = {moved.x, moved.y, moved.z},
        .sourceCount = static_cast<std::uint32_t>(slot.traced.size()),
        .seed = ++acoustics.seed,
        .restart = acoustics.pathsGeneration != acoustics.generation ? 1U : 0U,
    };
    rg::BufferId samples =
        graph.importBuffer(slot.samples, rg::ImportDesc{.name = "acoustic_samples"});
    constexpr rg::ResourceState kKept{.access = rg::Access::StorageRead,
                                      .stages = kCompute,
                                      .queue = rhi::QueueType::AsyncCompute};
    rg::BufferId paths = graph.importBuffer(
        acoustics.paths,
        rg::ImportDesc{.state = acoustics.pathsGeneration != 0 ? kKept : rg::ResourceState{},
                       .name = "acoustic_paths"});
    auto pass = graph.addPass(
        "acoustics", rhi::QueueType::AsyncCompute, [this, slotIndex](rg::PassContext& c) {
            const detail::AcousticState::Slot& traced = acoustics.slots.at(slotIndex);
            // Not before: a frame that does not fit is declared again.
            acoustics.pathsGeneration = acoustics.generation;
            acoustics.pathsOrigin = traced.origin;
            c.commands().bindPipeline(pipelines.acousticsDirect);
            c.commands().pushConstants(traced.params);
            constexpr std::uint32_t kDirectGroup = 8;
            c.commands().dispatch(traced.params.sourceCount * gpu::kAcousticPoints / kDirectGroup,
                                  1, 1);
            c.commands().bindPipeline(pipelines.acousticsPaths);
            c.commands().pushConstants(traced.params);
            constexpr std::uint32_t kPathGroup = 64;
            c.commands().dispatch(gpu::kAcousticPaths / kPathGroup, 1, 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    samples = pass.write(samples, rg::Access::StorageWrite, kCompute);
    paths = pass.write(paths, rg::Access::StorageWrite, kCompute);
    graph.exportBuffer(samples, rg::ResourceState{.access = rg::Access::HostRead,
                                                  .queue = rhi::QueueType::AsyncCompute});
    graph.exportBuffer(paths, kKept);
    slot.generation = acoustics.generation;
    return {};
}

void Renderer::Impl::destroyAcoustics() {
    for (const detail::AcousticState::Slot& slot : acoustics.slots) {
        device->destroyBuffer(slot.sources);
        device->destroyBuffer(slot.samples);
    }
    device->destroyBuffer(acoustics.paths);
}

const Acoustics& Renderer::acoustics() {
    impl_->updateAcoustics(
        static_cast<std::uint32_t>(impl_->device->frameIndex() % rhi::kFramesInFlight));
    return impl_->acoustics.result;
}

} // namespace kagami::renderer
