// SPDX-License-Identifier: Apache-2.0
#pragma once

// Denoiser dataset dumps (docs/rfc/0005-neural-denoising.md §4.2): the inputs the hand-written
// denoiser saw on the last Temporal frames of a gallery capture, its output and the Converge
// target, as .kdn files (one JSON header line, then raw planes).

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>

namespace kagami::mirror0 {

/// The last this many Temporal frames are dumped as 256² crops.
inline constexpr std::uint32_t kDumpFrames = 8;
inline constexpr std::uint32_t kDumpCrops = 4;
inline constexpr std::uint32_t kDumpCropSize = 256;

struct DumpView {
    std::filesystem::path dir; ///< Receives f<frame>_c<crop>.kdn and f<frame>_full.kdn.
    std::string scene;
    std::uint32_t seed = 0;
    std::uint32_t frames = 0; ///< Temporal frames of the capture; the last one is dumped whole.
    float ev100 = 0.0F;
    float verticalFov = 0.0F; ///< Radians; with the height it sets the À-Trous pixel scale.
    float panRate = 0.0F;
    bool animate = false;
};

class DenoiserDump {
public:
    /// `converge` holds the Converge capture's Radiance and Display readbacks.
    [[nodiscard]] static Result<DenoiserDump> create(DumpView view,
                                                     renderer::FrameReadback converge);

    /// Writes Temporal frame `frame` (1-based), which carries Radiance and Denoiser readbacks;
    /// the last frame also carries Display and is written whole as well.
    [[nodiscard]] Result<void> write(std::uint32_t frame,
                                     const renderer::FrameReadback& temporal) const;

private:
    DenoiserDump(DumpView view, renderer::FrameReadback converge);

    DumpView view_;
    renderer::FrameReadback converge_;
    std::array<std::array<std::uint32_t, 2>, kDumpCrops> crops_{}; ///< Top-left corners.
};

} // namespace kagami::mirror0
