// SPDX-License-Identifier: Apache-2.0
#pragma once

// Small pictures of models and materials (RFC 0006 §3.5), rendered beside the viewport so that its
// histories stay.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

class Previewer {
public:
    static constexpr std::uint32_t kPixels = 256; ///< Of a side.
    using Picture = std::vector<std::uint32_t>;   ///< RGBA8 in sRGB, the first row at the top.

    /// Of the output of the cooker in `cooked`. The device outlives it. The pipelines build in the
    /// background.
    [[nodiscard]] static Result<std::unique_ptr<Previewer>>
    create(rhi::Device& device, std::string_view shaders, const std::filesystem::path& cooked);

    /// Begins with a model or a material. What was not finished is given up. `edited` are the
    /// values of the material that are not cooked yet.
    [[nodiscard]] Result<void> start(const Guid& asset, bool material,
                                     const std::optional<runtime::CookedMaterial>& edited = {});
    void stop() { left_ = 0; }
    [[nodiscard]] bool busy() const { return left_ > 0; }
    /// Renders one frame, which costs about a millisecond. Returns the picture after the last.
    [[nodiscard]] Result<std::optional<Picture>> advance();

private:
    explicit Previewer(rhi::Device& device) : device_(&device) {}

    rhi::Device* device_;
    std::unique_ptr<renderer::Renderer> renderer_;
    std::unique_ptr<runtime::FrameBuilder> builder_;
    runtime::AssetLibrary assets_;
    std::uint32_t ball_ = 0;                ///< In assets_, to wear a material.
    std::unique_ptr<runtime::World> world_; ///< Null before the first start().
    std::uint32_t left_ = 0;                ///< Frames until the picture is done.
};

} // namespace kagami::editor
