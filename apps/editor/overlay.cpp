// SPDX-License-Identifier: Apache-2.0
#include "overlay.hpp"

#include <kagami/platform/system.hpp>

namespace kagami::editor {
Result<void> Overlay::init(const runtime::Registry& scene, rhi::Device& device,
                           std::string_view shaders) {
    const auto bytes = platform::readFile(KAGAMI_EDITOR_FONT);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    const auto font = fonts.addFont(*bytes);
    if (!font) {
        return std::unexpected(font.error());
    }
    auto created = render_2d::QuadBatcher::create(device, shaders, &atlas);
    if (!created) {
        return std::unexpected(created.error());
    }
    batch = std::move(*created);
    trial.emplace(scene, fonts, std::array{*font});
    return {};
}

renderer::OverlayRecorder Overlay::build(platform::ResizeEvent viewport) {
    if (trial->layout(viewport)) {
        batch->clear();
        trial->tree().draw(*batch);
        // Pack the first use of each glyph before caching this draw list.
        atlas.waitForGlyphs();
        batch->clear();
        trial->tree().draw(*batch);
    }
    return {.record =
                [](void* context, rg::RenderGraph& graph, rg::TextureId target,
                   platform::Extent extent) {
                    return static_cast<render_2d::QuadBatcher*>(context)->record(graph, target,
                                                                                 extent);
                },
            .context = batch.get()};
}
} // namespace kagami::editor
