// SPDX-License-Identifier: Apache-2.0
#include "ui_overlay.hpp"

#include <kagami/platform/system.hpp>

#include <cstddef>
#include <utility>
#include <vector>

namespace kagami::app {

Result<std::unique_ptr<UiOverlay>> UiOverlay::create(JobSystem& jobs, rhi::Device& device,
                                                     std::string_view shaders, const char* font,
                                                     const char* numberFont) {
    std::unique_ptr<UiOverlay> out(new UiOverlay(jobs));
    const auto add = [&](const char* file) {
        return platform::readFile(file).and_then(
            [&](const std::vector<std::byte>& bytes) { return out->fonts_.addFont(bytes); });
    };
    const auto text = add(font);
    if (!text) {
        return std::unexpected(text.error());
    }
    const auto numbers = add(numberFont);
    if (!numbers) {
        return std::unexpected(numbers.error());
    }
    out->chain_ = {*text, *numbers}; // The second has signs like ³ that the first lacks.
    out->numbers_ = *numbers;
    auto batch = render_2d::QuadBatcher::create(device, shaders, &out->atlas_);
    if (!batch) {
        return std::unexpected(batch.error());
    }
    out->batch_ = std::move(*batch);
    return out;
}

void UiOverlay::draw(const render_2d::UiTree& tree,
                     const std::function<void(render_2d::QuadBatcher&)>& below) {
    // The first pass asks for the glyphs that are new.
    for (int pass = 0; pass < 2; ++pass) {
        batch_->clear();
        if (below) {
            below(*batch_);
        }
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
