// SPDX-License-Identifier: Apache-2.0
#include "ui_overlay.hpp"

#include <kagami/platform/system.hpp>

#include <utility>

namespace kagami::app {

Result<std::unique_ptr<UiOverlay>> UiOverlay::create(JobSystem& jobs, rhi::Device& device,
                                                     std::string_view shaders, const char* font) {
    std::unique_ptr<UiOverlay> out(new UiOverlay(jobs));
    const auto bytes = platform::readFile(font);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    const auto id = out->fonts_.addFont(*bytes);
    if (!id) {
        return std::unexpected(id.error());
    }
    out->chain_ = {*id};
    auto batch = render_2d::QuadBatcher::create(device, shaders, &out->atlas_);
    if (!batch) {
        return std::unexpected(batch.error());
    }
    out->batch_ = std::move(*batch);
    return out;
}

void UiOverlay::draw(const render_2d::UiTree& tree) {
    // The first pass asks for the glyphs that are new.
    for (int pass = 0; pass < 2; ++pass) {
        batch_->clear();
        tree.draw(*batch_);
        atlas_.waitForGlyphs();
    }
}

renderer::OverlayRecorder UiOverlay::recorder() const {
    return {.record =
                [](void* context, rg::RenderGraph& graph, rg::TextureId target,
                   platform::Extent extent) {
                    return static_cast<render_2d::QuadBatcher*>(context)->record(graph, target,
                                                                                 extent);
                },
            .context = batch_.get()};
}

} // namespace kagami::app
