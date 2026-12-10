// SPDX-License-Identifier: Apache-2.0
// Fixed-camera glTF rendering with SDR, entity-id, Reverse-Z and per-pass timing exports.

#include <kagami/core/jobs.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace renderer = kagami::renderer;
namespace rhi = kagami::rhi;
namespace platform = kagami::platform;
using kagami::ErrorCode;
using kagami::JobSystem;
using kagami::makeError;
using kagami::Result;

constexpr platform::Extent kExtent{640, 360};
constexpr std::uint32_t kFrames = 64;
constexpr std::uint32_t kEntity = 1; // Every primitive belongs to the same glTF object.
constexpr renderer::CameraDesc kCamera{.position = {0.0, 0.0, 3.0}, .ev100 = 12.0F};

struct Options {
    std::filesystem::path output;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
};

Result<std::vector<std::uint32_t>> entityIds(const renderer::FrameReadback& capture,
                                             std::span<const renderer::InstanceDesc> instances) {
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
    const std::size_t pixels = std::size_t{capture.width} * capture.height;
    if (capture.display.size() != pixels || capture.depth.size() != pixels ||
        capture.visibility.size() != pixels * 2) {
        return makeError(ErrorCode::Internal, "capture dimensions do not match readbacks");
    }
    std::vector<std::uint32_t> entities(pixels, 0); // Background is entity 0, depth 0.
    std::size_t covered = 0;
    std::uint64_t brightness = 0;
    for (std::size_t i = 0; i < pixels; ++i) {
        const float depth = capture.depth[i];
        if (!std::isfinite(depth) || depth < 0.0F || depth > 1.0F) {
            return makeError(ErrorCode::Internal, "depth is not finite Reverse-Z in [0, 1]");
        }
        const std::uint32_t instance = capture.visibility[i * 2];
        if (instance == kagami::gpu::kInvalidInstance) {
            if (depth != 0.0F) {
                return makeError(ErrorCode::Internal, "background depth is not zero");
            }
            continue;
        }
        if (instance >= instances.size() || depth == 0.0F) {
            return makeError(ErrorCode::Internal, "visibility and depth disagree");
        }
        entities[i] = instances[instance].entity;
        ++covered;
        const std::uint32_t color = capture.display[i];
        brightness += (color & 255U) + ((color >> 8U) & 255U) + ((color >> 16U) & 255U);
    }
    if (covered == 0 || brightness == 0) {
        return makeError(ErrorCode::Internal, "model is absent or its SDR output is black");
    }
    return entities;
}

struct PassRecord {
    std::string name;
    rhi::QueueType queue = rhi::QueueType::Graphics;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

Result<void> exportCapture(const std::filesystem::path& directory,
                           const renderer::FrameReadback& capture,
                           std::span<const renderer::InstanceDesc> instances,
                           std::span<const PassRecord> passes, double period,
                           std::uint64_t capturedFrame, std::uint64_t timingFrame) {
    auto entities = entityIds(capture, instances);
    if (!entities) {
        return std::unexpected(entities.error());
    }
    const std::size_t pixels = entities->size();
    const auto covered = std::ranges::count_if(*entities, [](auto id) { return id != 0; });
    if (timingFrame != capturedFrame) {
        return makeError(ErrorCode::Internal, "GPU timings do not belong to the captured frame");
    }
    // Timings belong to the captured frame, published after its slot is recycled. Converge
    // frames light through the reference path tracer (docs/rendering.md §3.3).
    constexpr std::array<std::string_view, 5> kRequiredPasses{"visbuffer", "resolve",
                                                              "reference_pt", "encode", "readback"};
    for (const auto name : kRequiredPasses) {
        const auto pass = std::ranges::find(passes, name, &PassRecord::name);
        if (pass == passes.end() || pass->begin == 0 || pass->end <= pass->begin) {
            return makeError(ErrorCode::Unsupported,
                             "missing GPU timestamps for " + std::string(name));
        }
    }

    std::error_code error;
    if (!std::filesystem::create_directory(directory, error)) {
        return makeError(ErrorCode::Io, "output directory must be new: " + directory.string());
    }
    const std::string header = std::format("P6\n{} {}\n255\n", capture.width, capture.height);
    std::vector<std::byte> ppm;
    const auto headerBytes = std::as_bytes(std::span(header));
    ppm.reserve(headerBytes.size() + (pixels * 3));
    ppm.insert(ppm.end(), headerBytes.begin(), headerBytes.end());
    for (const std::uint32_t color : capture.display) {
        for (const unsigned shift : {0U, 8U, 16U}) {
            ppm.push_back(static_cast<std::byte>((color >> shift) & 255U));
        }
    }
    const auto colorResult = platform::writeFileAtomic(directory / "color.ppm", ppm);
    const auto idsResult = platform::writeFileAtomic(directory / "entity_ids.u32",
                                                     std::as_bytes(std::span(*entities)));
    const auto depthResult =
        platform::writeFileAtomic(directory / "depth.f32", std::as_bytes(std::span(capture.depth)));
    for (const auto* result : {&colorResult, &idsResult, &depthResult}) {
        if (!*result) {
            return std::unexpected(result->error());
        }
    }
    std::string timings;
    for (const auto& pass : passes) {
        if (pass.begin == 0 || pass.end <= pass.begin) {
            return makeError(ErrorCode::Internal, "invalid GPU pass interval");
        }
        if (!timings.empty()) {
            timings += ",\n";
        }
        timings += std::format(
            "    "
            "{{\"name\":\"{}\",\"queue\":\"{}\",\"begin_ticks\":{},\"end_ticks\":{},\"ms\":{}}}",
            pass.name, rhi::toString(pass.queue), pass.begin, pass.end,
            static_cast<double>(pass.end - pass.begin) * period * 1.0e-6);
    }
    constexpr std::string_view kByteOrder =
        std::endian::native == std::endian::little ? "little" : "big";
    std::string mapping;
    for (std::size_t i = 0; i < instances.size(); ++i) {
        if (!mapping.empty()) {
            mapping += ',';
        }
        mapping += std::format(R"({{"instance":{},"entity":{}}})", i, instances[i].entity);
    }
    const std::string metadata = std::format(
        "{{\n  \"width\":{},\"height\":{},\"row_order\":\"top_to_bottom\",\n"
        "  \"byte_order\":\"{}\",\"model\":\"Avocado\",\"background_entity\":0,\n"
        "  \"color\":\"color.ppm: RGB8 sRGB Rec.709\",\n"
        "  \"entity_ids\":\"entity_ids.u32: native uint32 per pixel\",\n"
        "  \"depth\":\"depth.f32: IEEE float32 infinite Reverse-Z; background=0\",\n"
        "  \"camera\":{{\"position\":[0,0,3],\"rotation_xyzw\":[0,0,0,1],"
        "\"vertical_fov_rad\":{},\"near_m\":{},\"ev100\":{}}},\n"
        "  \"light\":{{\"type\":\"directional\",\"direction\":[0,0,-1],\"lux\":20000}},\n"
        "  \"accumulated_frames\":{},\"sampling_seed_range\":[0,{}],\"captured_device_frame\":{},\n"
        "  \"timing_device_frame\":{},\"timestamp_period_ns\":{},\"covered_pixels\":{},\n"
        "  \"instances\":[{}],\n  \"passes\":[\n{}\n  ]\n}}\n",
        capture.width, capture.height, kByteOrder, kCamera.verticalFov, kCamera.nearPlane,
        kCamera.ev100, kFrames, kFrames - 1, capturedFrame, timingFrame, period, covered, mapping,
        timings);
    return platform::writeFileAtomic(directory / "diagnostics.json",
                                     std::as_bytes(std::span(metadata)));
}

Result<void> run(const Options& options) {
    auto jobs = JobSystem::create({});
    auto device = jobs.and_then([&](const std::unique_ptr<JobSystem>& j) {
        return rhi::Device::create({.applicationName = "kagami_render_demo",
                                    .validation = options.validation,
                                    .presentation = false,
                                    .jobs = j.get()});
    });
    if (!device) {
        return std::unexpected(device.error());
    }
    auto renderer = renderer::Renderer::create(**device, {.shaderDirectory = KAGAMI_SHADER_DIR});
    if (!renderer) {
        return std::unexpected(renderer.error());
    }
    auto assets = kagami::runtime::AssetLibrary::open(KAGAMI_RENDER_DEMO_ASSET_DIR);
    if (!assets) {
        return std::unexpected(assets.error());
    }
    const auto modelGuid = kagami::parseGuid("f5e4d3c2-b1a0-4876-9abc-def012345678");
    if (!modelGuid) {
        return makeError(ErrorCode::Internal, "invalid render demo model GUID");
    }
    const auto model = assets->load(**renderer, *modelGuid);
    if (!model) {
        return std::unexpected(model.error());
    }
    const auto& asset = assets->at(*model);
    const auto size = asset.boundsMax - asset.boundsMin;
    const float extent = std::max({size.x, size.y, size.z});
    if (!std::isfinite(extent) || extent <= 0.0F || asset.parts.empty()) {
        return makeError(ErrorCode::InvalidArgument, "model has no finite, nonempty bounds");
    }
    const float scale = 2.0F / extent;
    const auto center = (asset.boundsMin + asset.boundsMax) * 0.5F;
    const renderer::Placement placement{
        .position = {-center.x * scale, -center.y * scale, -center.z * scale},
        .scale = {scale, scale, scale}};
    std::vector<renderer::InstanceDesc> instances;
    instances.reserve(asset.parts.size());
    for (const auto& part : asset.parts) {
        instances.push_back({.mesh = part.mesh,
                             .material = part.material,
                             .entity = kEntity,
                             .current = placement,
                             .previous = placement});
    }
    const std::array lights{renderer::LightDesc{.intensity = 20000.0F}};
    renderer::FrameDesc frame{.camera = kCamera,
                              .previousCamera = kCamera,
                              .instances = instances,
                              .lights = lights,
                              .accumulation = renderer::Accumulation::Converge};
    renderer::FrameTarget target{.extent = kExtent};
    renderer::FrameReadback capture;
    std::uint64_t capturedFrame = 0;
    for (std::uint32_t i = 0; i < kFrames + rhi::kFramesInFlight; ++i) {
        if (auto opened = (*device)->beginFrame(); !opened) {
            return opened;
        }
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        target.readbacks = i + 1 == kFrames
                               ? renderer::Readback::Display | renderer::Readback::Visibility |
                                     renderer::Readback::Depth
                               : renderer::Readback::None;
        if (auto rendered = (*renderer)->renderFrame(frame, target); !rendered) {
            return rendered;
        }
        if (i + 1 == kFrames) {
            auto result = (*renderer)->readback();
            if (!result) {
                return std::unexpected(result.error());
            }
            capture = std::move(*result); // Own the pixels before recycling the readback slot.
            capturedFrame = (*device)->frameIndex();
        }
    }
    // Copy pass names before destroying the renderer; PassTiming::name views graph storage.
    std::vector<PassRecord> passes;
    for (const auto& pass : (*renderer)->stats().passes) {
        passes.push_back(PassRecord{.name = std::string(pass.name),
                                    .queue = pass.queue,
                                    .begin = pass.begin,
                                    .end = pass.end});
    }
    const double period = (*device)->timestampPeriod();
    const std::uint64_t timingFrame = (*device)->frameIndex() - rhi::kFramesInFlight;
    renderer->reset();
    if (auto idle = (*device)->waitIdle(); !idle) {
        return idle;
    }
    for (const auto& message : (*device)->takeValidationMessages()) {
        kagami::logError("{}: {}", message.messageId, message.text);
    }
    if ((*device)->validationMessageCount() != 0) {
        return makeError(ErrorCode::Internal, "Vulkan validation reported messages");
    }
    if (auto exported = exportCapture(options.output, capture, instances, passes, period,
                                      capturedFrame, timingFrame);
        !exported) {
        return exported;
    }
    kagami::logInfo("render demo exported to {}", options.output.string());
    return {};
}

} // namespace

int main(int argc, char** argv) try {
    Options options;
    const auto arguments = std::span<const char* const>(argv, static_cast<std::size_t>(argc));
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        const std::string_view argument = arguments[i];
        if (i + 1 == arguments.size()) {
            kagami::logError("expected --output DIR or --validation off|sync|gpuav");
            return 2;
        }
        const std::string_view value = arguments[++i];
        if (argument == "--output") {
            options.output = value;
        } else if (argument == "--validation" && value == "off") {
            options.validation = rhi::ValidationMode::Off;
        } else if (argument == "--validation" && value == "sync") {
            options.validation = rhi::ValidationMode::Synchronization;
        } else if (argument == "--validation" && value == "gpuav") {
            options.validation = rhi::ValidationMode::GpuAssisted;
        } else {
            kagami::logError("unknown option or value: {} {}", argument, value);
            return 2;
        }
    }
    if (options.output.empty()) {
        std::error_code error;
        const auto temporary = std::filesystem::temp_directory_path(error);
        if (error) {
            kagami::logError("cannot locate temporary directory: {}", error.message());
            return 1;
        }
        options.output =
            temporary / std::format("kagami-render-demo-{}", platform::monotonicNanoseconds());
    }
    if (auto result = run(options); !result) {
        kagami::logError("{}", result.error().message);
        return 1;
    }
    return 0;
} catch (const std::exception& error) {
    // Avoid formatting/allocation while handling an exception such as std::bad_alloc.
    static_cast<void>(std::fputs("render demo: ", stderr));
    static_cast<void>(std::fputs(error.what(), stderr));
    static_cast<void>(std::fputc('\n', stderr));
    return 1;
}
