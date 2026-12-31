// SPDX-License-Identifier: Apache-2.0
#include "tsnc_impl.hpp"

#include <kagami/render_graph/render_graph.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace kagami::tsnc {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;

std::array<float, 3> decodeRgb565Cpu(std::uint16_t raw) noexcept {
    const std::uint32_t c = raw;
    const auto r = static_cast<float>((c >> 11U) & 31U) / 31.0F;
    const auto g = static_cast<float>((c >> 5U) & 63U) / 63.0F;
    const auto b = static_cast<float>(c & 31U) / 31.0F;
    return {r, g, b};
}

std::array<std::array<float, 3>, 4> buildCpuPalette(std::uint16_t c0, std::uint16_t c1) noexcept {
    std::array<std::array<float, 3>, 4> pal{};
    pal[0] = decodeRgb565Cpu(c0);
    pal[1] = decodeRgb565Cpu(c1);
    for (std::size_t ch = 0; ch < 3; ++ch) {
        if (c0 > c1) {
            pal[2][ch] = ((2.0F * pal[0][ch]) + pal[1][ch]) / 3.0F;
            pal[3][ch] = (pal[0][ch] + (2.0F * pal[1][ch])) / 3.0F;
        } else {
            pal[2][ch] = 0.5F * (pal[0][ch] + pal[1][ch]);
            pal[3][ch] = pal[0][ch];
        }
    }
    return pal;
}

std::vector<std::array<float, 3>> decodeBc1PlaneCpu(const LatentPlane& plane) {
    std::vector<std::array<float, 3>> out(std::size_t{plane.width} * plane.height);
    const std::uint32_t bxCount = plane.width / 4U;
    const std::uint32_t byCount = plane.height / 4U;
    const std::span<const std::uint8_t> bytes(plane.bc1Bytes);
    for (std::uint32_t by = 0; by < byCount; ++by) {
        for (std::uint32_t bx = 0; bx < bxCount; ++bx) {
            const std::size_t offset = ((std::size_t{by} * bxCount) + bx) * 8U;
            std::uint16_t c0 = 0;
            std::uint16_t c1 = 0;
            std::uint32_t indices = 0;
            std::memcpy(&c0, bytes.subspan(offset, 2).data(), 2);
            std::memcpy(&c1, bytes.subspan(offset + 2U, 2).data(), 2);
            std::memcpy(&indices, bytes.subspan(offset + 4U, 4).data(), 4);
            const auto pal = buildCpuPalette(c0, c1);
            for (std::uint32_t ty = 0; ty < 4U; ++ty) {
                for (std::uint32_t tx = 0; tx < 4U; ++tx) {
                    const std::uint32_t i = (ty * 4U) + tx;
                    const std::uint32_t code = (indices >> (i * 2U)) & 3U;
                    const std::size_t px = (std::size_t{bx} * 4U) + tx;
                    const std::size_t py = (std::size_t{by} * 4U) + ty;
                    out[(py * plane.width) + px] = pal[code];
                }
            }
        }
    }
    return out;
}

std::uint32_t wrapCoordCpu(std::int32_t v, std::uint32_t size) noexcept {
    const auto s = static_cast<std::int32_t>(size);
    const std::int32_t m = v % s;
    return static_cast<std::uint32_t>(m < 0 ? m + s : m);
}

std::array<float, 3> sampleBilinearCpu(const std::vector<std::array<float, 3>>& img,
                                       std::uint32_t w, std::uint32_t h, float u, float v) {
    const float cx = (u * static_cast<float>(w)) - 0.5F;
    const float cy = (v * static_cast<float>(h)) - 0.5F;
    const auto x0i = static_cast<std::int32_t>(std::floor(cx));
    const auto y0i = static_cast<std::int32_t>(std::floor(cy));
    const float fx = cx - static_cast<float>(x0i);
    const float fy = cy - static_cast<float>(y0i);
    const std::uint32_t x0 = wrapCoordCpu(x0i, w);
    const std::uint32_t x1 = wrapCoordCpu(x0i + 1, w);
    const std::uint32_t y0 = wrapCoordCpu(y0i, h);
    const std::uint32_t y1 = wrapCoordCpu(y0i + 1, h);
    const auto& c00 = img[(std::size_t{y0} * w) + x0];
    const auto& c10 = img[(std::size_t{y0} * w) + x1];
    const auto& c01 = img[(std::size_t{y1} * w) + x0];
    const auto& c11 = img[(std::size_t{y1} * w) + x1];
    std::array<float, 3> res{};
    for (std::size_t ch = 0; ch < 3; ++ch) {
        const float top = c00[ch] + (fx * (c10[ch] - c00[ch]));
        const float bot = c01[ch] + (fx * (c11[ch] - c01[ch]));
        res[ch] = top + (fy * (bot - top));
    }
    return res;
}

template <std::uint32_t InN, std::uint32_t OutN>
std::array<float, OutN> evalLayerCpu(const std::array<float, InN>& in,
                                     const std::array<float, kWeightCount>& w, std::uint32_t wOff,
                                     std::uint32_t bOff, bool relu) {
    std::array<float, OutN> out{};
    for (std::uint32_t j = 0; j < OutN; ++j) {
        float sum = w[bOff + j];
        for (std::uint32_t i = 0; i < InN; ++i) {
            sum += in[i] * w[wOff + (i * OutN) + j];
        }
        out[j] = relu ? std::max(sum, 0.0F) : sum;
    }
    return out;
}

struct ScopedDecodeResources {
    rhi::Device* device = nullptr;
    std::vector<rhi::TextureHandle> latentTex;
    std::vector<rhi::BufferHandle> stagingBufs;
    rhi::BufferHandle weightBuf;
    rhi::BufferHandle outputDev;
    rhi::BufferHandle outputHost;

    explicit ScopedDecodeResources(rhi::Device& dev) : device(&dev) {}
    ScopedDecodeResources(const ScopedDecodeResources&) = delete;
    ScopedDecodeResources& operator=(const ScopedDecodeResources&) = delete;
    ScopedDecodeResources(ScopedDecodeResources&&) = delete;
    ScopedDecodeResources& operator=(ScopedDecodeResources&&) = delete;

    ~ScopedDecodeResources() {
        for (const rhi::TextureHandle t : latentTex) {
            if (t.isValid()) {
                device->destroyTexture(t);
            }
        }
        for (const rhi::BufferHandle b : stagingBufs) {
            if (b.isValid()) {
                device->destroyBuffer(b);
            }
        }
        for (const rhi::BufferHandle b : {weightBuf, outputDev, outputHost}) {
            if (b.isValid()) {
                device->destroyBuffer(b);
            }
        }
    }
};

Result<void> createDecodeResources(rhi::Device& device, const TsncAsset& asset,
                                   ScopedDecodeResources& res, std::uint64_t outBytes) {
    for (const LatentPlane& plane : asset.latents) {
        auto tex = device.createTexture(
            rhi::TextureDesc{.width = plane.width,
                             .height = plane.height,
                             .format = rhi::Format::Bc1RgbUnorm,
                             .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                             .category = rhi::MemoryCategory::Textures,
                             .debugName = "tsnc_bc1_latent"});
        if (!tex) {
            return std::unexpected(tex.error());
        }
        res.latentTex.push_back(*tex);

        auto stg = device.createBuffer(rhi::BufferDesc{.size = plane.bc1Bytes.size(),
                                                       .usage = rhi::BufferUsage::TransferSrc,
                                                       .location = rhi::MemoryLocation::Upload,
                                                       .category = rhi::MemoryCategory::Staging,
                                                       .debugName = "tsnc_bc1_upload"});
        if (!stg) {
            return std::unexpected(stg.error());
        }
        std::memcpy(device.mappedBytes(*stg).data(), plane.bc1Bytes.data(), plane.bc1Bytes.size());
        res.stagingBufs.push_back(*stg);
    }

    const std::uint64_t weightBytes = asset.weightsFp16.size() * sizeof(std::uint16_t);
    auto wBuf = device.createBuffer(rhi::BufferDesc{.size = weightBytes,
                                                    .usage = rhi::BufferUsage::Storage,
                                                    .location = rhi::MemoryLocation::Upload,
                                                    .category = rhi::MemoryCategory::Staging,
                                                    .debugName = "tsnc_decode_weights"});
    if (!wBuf) {
        return std::unexpected(wBuf.error());
    }
    res.weightBuf = *wBuf;
    std::memcpy(device.mappedBytes(res.weightBuf).data(), asset.weightsFp16.data(), weightBytes);

    auto oDev = device.createBuffer(
        rhi::BufferDesc{.size = outBytes,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc,
                        .location = rhi::MemoryLocation::Device,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "tsnc_decode_out"});
    if (!oDev) {
        return std::unexpected(oDev.error());
    }
    res.outputDev = *oDev;

    auto oHost = device.createBuffer(rhi::BufferDesc{.size = outBytes,
                                                     .usage = rhi::BufferUsage::TransferDst,
                                                     .location = rhi::MemoryLocation::Readback,
                                                     .category = rhi::MemoryCategory::Staging,
                                                     .debugName = "tsnc_decode_rb"});
    if (!oHost) {
        return std::unexpected(oHost.error());
    }
    res.outputHost = *oHost;
    return {};
}

Result<void> uploadBc1Textures(rhi::Device& device, const ScopedDecodeResources& res) {
    rg::RenderGraph graph(&device);
    std::array<rg::TextureId, kMaxLatents> texIds{};
    std::array<rg::BufferId, kMaxLatents> stgIds{};
    const std::size_t count = res.latentTex.size();
    for (std::size_t k = 0; k < count; ++k) {
        texIds[k] = graph.importTexture(res.latentTex[k], rg::ImportDesc{.name = "bc1_tex"});
        stgIds[k] = graph.importBuffer(res.stagingBufs[k], rg::ImportDesc{.name = "bc1_stg"});
    }
    auto pass = graph.addPass(
        "tsnc_upload_bc1", rhi::QueueType::Graphics, [&texIds, &stgIds, count](rg::PassContext& c) {
            for (std::size_t k = 0; k < count; ++k) {
                c.commands().copyBufferToTexture(c.buffer(stgIds[k]), 0, c.texture(texIds[k]), 0);
            }
        });
    for (std::size_t k = 0; k < count; ++k) {
        pass.read(stgIds[k], rg::Access::TransferSrc);
        texIds[k] = pass.write(texIds[k], rg::Access::TransferDst);
        graph.exportTexture(
            texIds[k], rg::ResourceState{.access = rg::Access::SampledRead, .stages = kCompute});
    }
    if (auto r = device.beginFrame(); !r) {
        return r;
    }
    if (auto r = graph.execute(); !r) {
        return r;
    }
    return device.wait(graph.exportSyncPoint(texIds[0]));
}

Result<double> runTimedDecode(rhi::Device& device, const ScopedDecodeResources& res,
                              rhi::PipelineHandle pipe, const GpuDecodeParams& params,
                              std::uint64_t outBytes, std::uint32_t repeats) {
    const std::uint32_t gx = (params.width + 7U) / 8U;
    const std::uint32_t gy = (params.height + 7U) / 8U;
    const std::uint32_t totalRuns = std::max(1U, repeats) + rhi::kFramesInFlight;
    const double tickToMs = device.timestampPeriod() * 1e-6;
    std::vector<double> samplesMs;

    rg::RenderGraph graph(&device);
    for (std::uint32_t run = 0; run < totalRuns; ++run) {
        graph.reset();
        const bool lastRun = (run + 1U == totalRuns);
        std::array<rg::TextureId, kMaxLatents> texIds{};
        for (std::size_t k = 0; k < res.latentTex.size(); ++k) {
            texIds[k] = graph.importTexture(
                res.latentTex[k],
                rg::ImportDesc{.state = rg::ResourceState{.access = rg::Access::SampledRead,
                                                          .stages = kCompute},
                               .name = "bc1_tex"});
        }
        const rg::BufferId wId =
            graph.importBuffer(res.weightBuf, rg::ImportDesc{.name = "decode_weights"});
        rg::BufferId oId = graph.importBuffer(res.outputDev, rg::ImportDesc{.name = "decode_out"});

        const GpuDecodeParams* pPtr = &params;
        {
            auto pass = graph.addPass("tsnc_decode", rhi::QueueType::Graphics,
                                      [pipe, pPtr, gx, gy](rg::PassContext& c) {
                                          c.commands().bindPipeline(pipe);
                                          c.commands().pushConstants(*pPtr);
                                          c.commands().dispatch(gx, gy, 1U);
                                      });
            for (std::size_t k = 0; k < res.latentTex.size(); ++k) {
                pass.read(texIds[k], rg::Access::SampledRead, kCompute);
            }
            pass.read(wId, rg::Access::StorageRead, kCompute);
            oId = pass.write(oId, rg::Access::StorageWrite, kCompute);
        }

        rg::BufferId syncBuf = oId;
        if (lastRun) {
            rg::BufferId rbId =
                graph.importBuffer(res.outputHost, rg::ImportDesc{.name = "decode_rb"});
            auto copyPass = graph.addPass("tsnc_decode_rb", rhi::QueueType::Graphics,
                                          [oId, rbId, outBytes](rg::PassContext& c) {
                                              c.commands().copyBuffer(c.buffer(oId), 0,
                                                                      c.buffer(rbId), 0, outBytes);
                                          });
            copyPass.read(oId, rg::Access::TransferSrc);
            rbId = copyPass.write(rbId, rg::Access::TransferDst);
            graph.exportBuffer(rbId, rg::ResourceState{.access = rg::Access::HostRead});
            syncBuf = rbId;
        } else {
            graph.exportBuffer(
                oId, rg::ResourceState{.access = rg::Access::StorageRead, .stages = kCompute});
        }

        if (auto r = device.beginFrame(); !r) {
            return std::unexpected(r.error());
        }
        if (auto r = graph.execute(); !r) {
            return std::unexpected(r.error());
        }
        for (const rg::PassTiming& t : graph.passTimings()) {
            if (t.name == "tsnc_decode" && t.end >= t.begin) {
                samplesMs.push_back(static_cast<double>(t.end - t.begin) * tickToMs);
            }
        }
        if (lastRun) {
            if (auto r = device.wait(graph.exportSyncPoint(syncBuf)); !r) {
                return std::unexpected(r.error());
            }
        }
    }

    if (samplesMs.empty()) {
        return 0.0;
    }
    std::ranges::sort(samplesMs);
    return samplesMs[samplesMs.size() / 2U];
}

} // namespace

Result<DecodeResult> TsncCodec::decode(const TsncAsset& asset, DecodeBackend backend, float lod,
                                       std::uint32_t timingRepeats) {
    if (asset.width == 0 || asset.height == 0 || asset.channelCount == 0 ||
        asset.channelCount > kOutputDim || asset.latents.empty() ||
        asset.latents.size() > kMaxLatents) {
        return makeError(ErrorCode::InvalidArgument, "invalid TSNC asset for decode");
    }
    if (backend == DecodeBackend::CooperativeMatrix && !impl_->decodeWmma.isValid()) {
        return makeError(ErrorCode::Unsupported,
                         "device does not support VK_KHR_cooperative_matrix (16x16x16 FP16)");
    }

    const bool wantWmma = backend == DecodeBackend::CooperativeMatrix ||
                          (backend == DecodeBackend::Auto && impl_->decodeWmma.isValid());
    const rhi::PipelineHandle pipe = wantWmma ? impl_->decodeWmma : impl_->decodeFma;
    const DecodeBackend used = wantWmma ? DecodeBackend::CooperativeMatrix : DecodeBackend::Fma;

    rhi::Device& device = *impl_->device;
    const std::uint64_t outFloats = std::uint64_t{asset.width} * asset.height * asset.channelCount;
    const std::uint64_t outBytes = outFloats * sizeof(float);

    ScopedDecodeResources res(device);
    if (auto r = createDecodeResources(device, asset, res, outBytes); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = uploadBc1Textures(device, res); !r) {
        return std::unexpected(r.error());
    }

    GpuDecodeParams params{.samplerSlot = device.samplerIndex(impl_->repeatSampler),
                           .width = asset.width,
                           .height = asset.height,
                           .channelCount = asset.channelCount,
                           .latentCount = static_cast<std::uint32_t>(asset.latents.size()),
                           .weightsFp16 = device.bufferAddress(res.weightBuf),
                           .outputPixels = device.bufferAddress(res.outputDev),
                           .lod = lod,
                           .pad = 0};
    for (std::size_t k = 0; k < res.latentTex.size(); ++k) {
        params.latentTextures[k] = device.sampledIndex(res.latentTex[k]);
    }

    const auto medianMs = runTimedDecode(device, res, pipe, params, outBytes, timingRepeats);
    if (!medianMs) {
        return std::unexpected(medianMs.error());
    }
    if (auto r = device.waitIdle(); !r) {
        return std::unexpected(r.error());
    }

    std::vector<float> pixels(outFloats);
    std::memcpy(pixels.data(), device.mappedBytes(res.outputHost).data(), outBytes);
    return DecodeResult{.pixels = std::move(pixels), .backendUsed = used, .gpuDecodeMs = *medianMs};
}

std::vector<float> TsncCodec::decodeCpuReference(const TsncAsset& asset) {
    std::vector<std::vector<std::array<float, 3>>> planes;
    planes.reserve(asset.latents.size());
    for (const LatentPlane& p : asset.latents) {
        planes.push_back(decodeBc1PlaneCpu(p));
    }
    std::array<float, kWeightCount> w{};
    for (std::uint32_t i = 0; i < kWeightCount; ++i) {
        w[i] = halfToFloat(asset.weightsFp16[i]);
    }

    std::vector<float> out(std::size_t{asset.width} * asset.height * asset.channelCount);
    for (std::uint32_t y = 0; y < asset.height; ++y) {
        const float v = (static_cast<float>(y) + 0.5F) / static_cast<float>(asset.height);
        for (std::uint32_t x = 0; x < asset.width; ++x) {
            const float u = (static_cast<float>(x) + 0.5F) / static_cast<float>(asset.width);
            std::array<float, kInputDim> in{};
            for (std::size_t k = 0; k < planes.size(); ++k) {
                const auto s = sampleBilinearCpu(planes[k], asset.latents[k].width,
                                                 asset.latents[k].height, u, v);
                in[(k * 3U) + 0U] = s[0];
                in[(k * 3U) + 1U] = s[1];
                in[(k * 3U) + 2U] = s[2];
            }
            const auto h1 = evalLayerCpu<kInputDim, kHidden1>(in, w, kW1Offset, kB1Offset, true);
            const auto h2 = evalLayerCpu<kHidden1, kHidden2>(h1, w, kW2Offset, kB2Offset, true);
            const auto yOut =
                evalLayerCpu<kHidden2, kOutputDim>(h2, w, kW3Offset, kB3Offset, false);
            const std::size_t base = ((std::size_t{y} * asset.width) + x) * asset.channelCount;
            for (std::uint32_t o = 0; o < asset.channelCount; ++o) {
                out[base + o] = yOut[o];
            }
        }
    }
    return out;
}

QualityMetrics computeMetrics(std::span<const float> reference,
                              std::span<const float> reconstructed, std::uint32_t channelCount) {
    QualityMetrics m;
    if (channelCount == 0 || reference.size() != reconstructed.size() || reference.empty()) {
        return m;
    }
    const std::size_t pixelCount = reference.size() / channelCount;
    std::vector<double> mse(channelCount, 0.0);
    double totalMse = 0.0;
    for (std::size_t p = 0; p < pixelCount; ++p) {
        for (std::uint32_t c = 0; c < channelCount; ++c) {
            const double diff =
                static_cast<double>(reference[(p * channelCount) + c]) -
                static_cast<double>(std::clamp(reconstructed[(p * channelCount) + c], 0.0F, 1.0F));
            const double sq = diff * diff;
            mse[c] += sq;
            totalMse += sq;
        }
    }
    m.channelRmse.resize(channelCount);
    m.channelPsnrDb.resize(channelCount);
    const auto toPsnr = [](double meanSq) {
        return meanSq <= 1e-12 ? 120.0 : -10.0 * std::log10(meanSq);
    };
    for (std::uint32_t c = 0; c < channelCount; ++c) {
        const double chMse = mse[c] / static_cast<double>(pixelCount);
        m.channelRmse[c] = std::sqrt(chMse);
        m.channelPsnrDb[c] = toPsnr(chMse);
    }
    const double allMse = totalMse / static_cast<double>(reference.size());
    m.overallRmse = std::sqrt(allMse);
    m.overallPsnrDb = toPsnr(allMse);
    return m;
}

} // namespace kagami::tsnc
