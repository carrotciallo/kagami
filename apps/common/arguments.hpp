// SPDX-License-Identifier: Apache-2.0
#pragma once

// Values of command line options.

#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <charconv>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>

namespace kagami::app {

/// The whole of `text` as a number.
template <typename T>
[[nodiscard]] std::optional<T> parseNumber(std::string_view text) {
    T value{};
    const char* last = std::to_address(text.end());
    const auto [end, error] = std::from_chars(std::to_address(text.begin()), last, value);
    return error == std::errc{} && end == last ? std::optional(value) : std::nullopt;
}

[[nodiscard]] inline std::optional<rhi::ValidationMode> parseValidation(std::string_view text) {
    if (text == "off") {
        return rhi::ValidationMode::Off;
    }
    if (text == "core") {
        return rhi::ValidationMode::Core;
    }
    if (text == "sync") {
        return rhi::ValidationMode::Synchronization;
    }
    if (text == "gpuav") {
        return rhi::ValidationMode::GpuAssisted;
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<renderer::QualityTier> parseQuality(std::string_view text) {
    if (text == "low") {
        return renderer::QualityTier::Low;
    }
    if (text == "medium") {
        return renderer::QualityTier::Medium;
    }
    if (text == "high") {
        return renderer::QualityTier::High;
    }
    if (text == "ultra") {
        return renderer::QualityTier::Ultra;
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<renderer::Upscaler> parseUpscaler(std::string_view text) {
    if (text == "taau") {
        return renderer::Upscaler::Taau;
    }
    if (text == "fsr3") {
        return renderer::Upscaler::Fsr3;
    }
    if (text == "dlss") {
        return renderer::Upscaler::Dlss;
    }
    if (text == "dlss-rr") {
        return renderer::Upscaler::DlssRr;
    }
    if (text == "fsr4") {
        return renderer::Upscaler::Fsr4;
    }
    if (text == "xess") {
        return renderer::Upscaler::Xess;
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<renderer::DrtLook> parseLook(std::string_view text) {
    if (text == "aces") {
        return renderer::DrtLook::Aces;
    }
    if (text == "agx") {
        return renderer::DrtLook::Agx;
    }
    return std::nullopt;
}

} // namespace kagami::app
