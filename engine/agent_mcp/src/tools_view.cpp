// SPDX-License-Identifier: Apache-2.0
// View tools: capture with luminance telemetry, and picking.
#include "tools.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/runtime/settings.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace kagami::agent_mcp {
namespace {

[[nodiscard]] std::string hexColor(const std::array<std::uint8_t, 3>& rgb) {
    return std::format("#{:02x}{:02x}{:02x}", rgb[0], rgb[1], rgb[2]);
}

/// RGBA8 bytes of an SDR display readback (one R | G << 8 | B << 16 | A << 24 word per pixel).
[[nodiscard]] std::vector<std::uint8_t> displayBytes(const std::vector<std::uint32_t>& words) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(words.size() * 4);
    for (const std::uint32_t w : words) {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            bytes.push_back(static_cast<std::uint8_t>(w >> shift));
        }
    }
    return bytes;
}

[[nodiscard]] Result<ToolOutput::Image> png(const renderer::FrameReadback& frame,
                                            std::span<const std::uint8_t> rgba) {
    auto encoded = encodePng(frame.width, frame.height, rgba);
    if (!encoded) {
        return std::unexpected(encoded.error());
    }
    return ToolOutput::Image{.mimeType = "image/png", .base64 = base64(*encoded)};
}

} // namespace

Result<renderer::FrameReadback> Session::renderView(renderer::Readback readbacks,
                                                    std::array<std::uint32_t, 2> pickPixel,
                                                    renderer::Accumulation accumulation,
                                                    bool forceReset) {
    if (targets_.device == nullptr || targets_.renderer == nullptr || targets_.builder == nullptr ||
        targets_.assets == nullptr) {
        return makeError(ErrorCode::Unsupported, "this session has no renderer to capture with");
    }
    if (auto begun = targets_.device->beginFrame(); !begun) {
        return std::unexpected(begun.error());
    }
    auto desc = targets_.builder->build(*targets_.world, *targets_.assets, *targets_.renderer);
    if (!desc) {
        return std::unexpected(desc.error());
    }
    if (pose_) {
        desc->camera.position = pose_->position;
        desc->camera.rotation = pose_->rotation;
    }
    if (previousPose_) {
        desc->previousCamera.position = previousPose_->position;
        desc->previousCamera.rotation = previousPose_->rotation;
    }
    if (viewCameras_) {
        desc->camera = (*viewCameras_)[0];
        desc->previousCamera = (*viewCameras_)[1];
    }
    std::vector<renderer::LightDesc> lights;
    if (viewSun_) {
        lights.assign(desc->lights.begin(), desc->lights.end());
        const auto sun = std::ranges::find_if(lights, &renderer::LightDesc::sun);
        if (sun == lights.end()) {
            return makeError(ErrorCode::NotFound, "the world has no Sun light to replace");
        }
        sun->placement.rotation = viewSun_->rotation;
        sun->intensity = viewSun_->intensity;
        sun->color = viewSun_->color;
        sun->angularRadius = viewSun_->angularRadius;
        desc->lights = lights;
    }
    desc->accumulation = accumulation;
    desc->bloom = bloom_;
    desc->flare = flare_;
    desc->glare = glare_;
    desc->vignette = vignette_;
    applyGraphics(*desc);
    const bool internalReadback = has(readbacks, renderer::Readback::Motion) ||
                                  has(readbacks, renderer::Readback::Visibility) ||
                                  has(readbacks, renderer::Readback::Depth);
    if (accumulation != renderer::Accumulation::Temporal || internalReadback) {
        desc->upscaling = renderer::NoUpscale{};
    }
    desc->resetHistory = desc->resetHistory || forceReset;
    const renderer::FrameTarget target{
        .extent = extent_,
        .encoding = rhi::DisplayEncoding::Sdr,
        .readbacks = readbacks,
        .pickPixel = pickPixel,
        .displayTransform = renderer::drtPreset(renderer::DrtPreset::Sdr, look_, 0.0, {})};
    if (auto rendered = targets_.renderer->renderFrame(*desc, target); !rendered) {
        return std::unexpected(rendered.error());
    }
    if (readbacks == renderer::Readback::None) {
        return renderer::FrameReadback{};
    }
    return targets_.renderer->readback();
}

void Session::applyGraphics(renderer::FrameDesc& frame) const noexcept {
    frame.giBlock = giBlock_;
    frame.subsurface = subsurface_;
    frame.ultraTransmission = ultraTransmission_;
    frame.upscaling = upscaling_;
}

ToolOutput Session::renderSettings(const ToolCall& call) {
    if (targets_.renderer == nullptr) {
        return toolError("this session has no renderer");
    }
    using renderer::QualityTier;
    constexpr std::array<std::pair<std::string_view, QualityTier>, 4> kTiers{
        {{"Low", QualityTier::Low},
         {"Medium", QualityTier::Medium},
         {"High", QualityTier::High},
         {"Ultra", QualityTier::Ultra}}};
    using renderer::Upscaler;
    constexpr std::array<std::string_view, 2> kUpscalers{"OIDN", "DLSS-RR"}; // As the enum.
    const auto subsurface = [](QualityTier tier) { return tier >= QualityTier::High; };

    const std::span tiers(kTiers);

    const auto quality = json::string(call.args, "quality");
    const auto tier = std::ranges::find(tiers, quality.value_or(""),
                                        &std::pair<std::string_view, QualityTier>::first);
    const auto scale = json::number(call.args, "render_scale");
    if (scale && *scale != 0.0 && *scale < 0.5) { // The schema has no gaps.
        return toolError("render_scale is 0 or in [0.5, 1]");
    }
    const auto rate = json::number(call.args, "frame_rate");
    const auto upscalerName = json::string(call.args, "upscaler");
    std::optional<Upscaler> requested;
    if (upscalerName) {
        requested = static_cast<Upscaler>(std::ranges::find(kUpscalers, *upscalerName) -
                                          kUpscalers.begin());
        if (!targets_.renderer->upscalerAvailable(*requested)) {
            return toolError(
                std::format("{} is not available on this GPU, driver or build", *upscalerName));
        }
    }

    if (tier != tiers.end()) {
        giBlock_ = renderer::qualityGiBlock(tier->second);
        subsurface_ = subsurface(tier->second);
        ultraTransmission_ = tier->second == QualityTier::Ultra;
        targets_.renderer->setFogGrid(renderer::qualityFogGrid(tier->second));
    }
    float shown = 0.0F; // Dynamic.
    auto upscaler = Upscaler::Oidn;
    if (std::holds_alternative<renderer::NoUpscale>(upscaling_) ||
        std::holds_alternative<renderer::NativeSurfaces>(upscaling_)) {
        shown = 1.0F;
    } else if (const auto* upscale = std::get_if<renderer::Upscale>(&upscaling_)) {
        shown = upscale->frameBudgetMs ? 0.0F : upscale->renderScale;
        upscaler = upscale->upscaler;
    } else {
        upscaler = std::get<renderer::FitMemory>(upscaling_).upscaler;
    }
    upscaler = requested.value_or(upscaler);
    if (scale || rate || upscalerName) {
        frameRate_ = static_cast<float>(rate.value_or(static_cast<double>(frameRate_)));
        shown = static_cast<float>(scale.value_or(static_cast<double>(shown)));
        upscaling_ = runtime::upscalingOf(shown, frameRate_, upscaler);
    }

    // The host may have set its own mix.
    const auto now = std::ranges::find_if(tiers, [&](const auto& entry) {
        return renderer::qualityGiBlock(entry.second) == giBlock_ &&
               subsurface(entry.second) == subsurface_ &&
               (entry.second == QualityTier::Ultra) == ultraTransmission_;
    });
    const std::string_view name = now != tiers.end() ? now->first : "Custom";
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_strncpy(doc.get(), root, "quality", name.data(), name.size());
    yyjson_mut_obj_add_real(doc.get(), root, "render_scale", static_cast<double>(shown));
    yyjson_mut_obj_add_real(doc.get(), root, "frame_rate", static_cast<double>(frameRate_));
    const std::string_view shownUpscaler = kUpscalers.at(static_cast<std::size_t>(upscaler));
    yyjson_mut_obj_add_strn(doc.get(), root, "upscaler", shownUpscaler.data(),
                            shownUpscaler.size());
    return toolResult(doc.get(), root);
}

Result<void> Session::resize(const ToolCall& call) {
    if (const yyjson_val* width = yyjson_obj_get(call.args, "width"); width != nullptr) {
        extent_.width = static_cast<std::uint32_t>(yyjson_get_uint(width));
    }
    if (const yyjson_val* height = yyjson_obj_get(call.args, "height"); height != nullptr) {
        extent_.height = static_cast<std::uint32_t>(yyjson_get_uint(height));
    }
    return {};
}

ToolOutput Session::capture(const ToolCall& call) {
    if (auto resized = resize(call); !resized) {
        return toolError(resized.error().message);
    }
    std::uint32_t frames = 1;
    if (const yyjson_val* acc = yyjson_obj_get(call.args, "accumulate_frames"); acc != nullptr) {
        frames = static_cast<std::uint32_t>(yyjson_get_uint(acc));
    }
    // One frame continues the running temporal history; several average 1/N from scratch.
    const renderer::Accumulation mode =
        frames > 1 ? renderer::Accumulation::Converge : renderer::Accumulation::Temporal;
    Result<renderer::FrameReadback> frame;
    for (std::uint32_t i = 0; i < frames; ++i) {
        const renderer::Readback readbacks =
            i + 1 == frames ? renderer::Readback::Radiance | renderer::Readback::Display
                            : renderer::Readback::None;
        frame = renderView(readbacks, {0, 0}, mode, frames > 1 && i == 0);
        if (!frame) {
            return toolError(frame.error().message);
        }
    }

    const float ev100 = targets_.renderer->stats().ev100;
    const LuminanceStats stats = luminanceStats(frame->radiance, ev100);
    auto sdr = png(*frame, displayBytes(frame->display));
    auto falseColorPng = png(*frame, falseColor(frame->radiance, ev100));
    if (!sdr || !falseColorPng) {
        return toolError("PNG encoding failed");
    }

    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_obj_add_uint(d, root, "width", frame->width);
    yyjson_mut_obj_add_uint(d, root, "height", frame->height);
    yyjson_mut_obj_add_uint(d, root, "frames", frames);
    yyjson_mut_obj_add_uint(d, root, "tick", targets_.world->tickIndex());
    yyjson_mut_obj_add_real(d, root, "ev100", ev100);
    yyjson_mut_val* nits = yyjson_mut_obj(d);
    yyjson_mut_obj_add_real(d, nits, "p50", stats.p50);
    yyjson_mut_obj_add_real(d, nits, "p95", stats.p95);
    yyjson_mut_obj_add_real(d, nits, "p99", stats.p99);
    yyjson_mut_obj_add_real(d, nits, "max", stats.max);
    yyjson_mut_obj_add_val(d, root, "luminance_nits", nits);
    yyjson_mut_obj_add_real(d, root, "p99_relative", stats.p99Relative);
    yyjson_mut_obj_add_uint(d, root, "non_finite_pixels", stats.nonFinite);
    yyjson_mut_obj_add_bool(d, root, "overdriven", stats.overdriven);
    yyjson_mut_val* legend = yyjson_mut_arr(d);
    const auto bands = falseColorBands();
    for (std::size_t i = 0; i < bands.size(); ++i) {
        const FalseColorBand& band = bands[i];
        yyjson_mut_val* item = yyjson_mut_arr_add_obj(d, legend);
        const std::string color = hexColor(band.color);
        yyjson_mut_obj_add_strncpy(d, item, "color", color.data(), color.size());
        yyjson_mut_obj_add_strn(d, item, "label", band.label.data(), band.label.size());
        yyjson_mut_obj_add_real(d, item, "fraction", stats.bandFractions[i]);
    }
    yyjson_mut_obj_add_val(d, root, "false_color_legend", legend);
    yyjson_mut_obj_add_str(d, root, "images",
                           "[0] SDR display (ACES 2.0, 100 nits), [1] false color");
    ToolOutput output = toolResult(d, root);
    output.images = {std::move(*sdr), std::move(*falseColorPng)};
    return output;
}

ToolOutput Session::pick(const ToolCall& call) {
    if (extent_.width == 0 || extent_.height == 0) {
        return toolError("view extent is zero");
    }
    const double u = json::requireNumber(call.args, "u");
    const double v = json::requireNumber(call.args, "v");
    const auto pixel = [](double t, std::uint32_t size) {
        return std::min(static_cast<std::uint32_t>(t * size), size - 1);
    };
    const std::array pickPixel{pixel(u, extent_.width), pixel(v, extent_.height)};
    const auto frame =
        renderView(renderer::Readback::Pick, pickPixel, renderer::Accumulation::Temporal, false);
    if (!frame) {
        return toolError(frame.error().message);
    }
    const renderer::PickHit hit = frame->pick.value_or(renderer::PickHit{});
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_obj_add_bool(d, root, "hit", hit.hit);
    yyjson_mut_obj_add_val(
        d, root, "pixel",
        json::array(d, {static_cast<double>(pickPixel[0]), static_cast<double>(pickPixel[1])}));
    if (hit.hit) {
        // The GPU stores entity indices; the live handle at that index is the hit.
        const runtime::Registry& registry = targets_.world->registry();
        const runtime::Entity entity = registry.entityAt(hit.entity);
        yyjson_mut_obj_add_uint(d, root, "entity", entity.packed());
        const std::string_view name = runtime::nameOf(registry, entity);
        yyjson_mut_obj_add_strncpy(d, root, "entity_name", name.data(), name.size());
        yyjson_mut_obj_add_uint(d, root, "material", hit.material);
        yyjson_mut_obj_add_val(d, root, "world_position", json::vec3(d, hit.position));
    }
    return toolResult(d, root);
}

} // namespace kagami::agent_mcp
