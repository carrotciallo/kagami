// SPDX-License-Identifier: Apache-2.0
#include "overlay.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>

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
    trial = std::make_unique<Trial>(scene, fonts, std::array{*font},
                                    platform::userLocale().starts_with("zh") ? Language::Chinese
                                                                             : Language::English);
    return {};
}

void Overlay::apply(runtime::World& world, runtime::FrameBuilder& builder) const {
    for (const runtime::Command& command : trial->takeCommands()) {
        if (auto applied = world.apply(command); !applied) {
            logWarn("editor: {}", applied.error().message);
            trial->reload();
            continue;
        }
        builder.keepHistory();
    }
}

renderer::OverlayRecorder Overlay::build(platform::ResizeEvent viewport) {
    // A transition that starts after idle frames has not run in them.
    constexpr float kLongest = 1.0F / 30.0F;
    const std::uint64_t now = platform::monotonicNanoseconds();
    const auto passed = static_cast<float>(static_cast<double>(now - shownAt) * 1e-9);
    shownAt = now;
    if (trial->layout(viewport, std::min(passed, kLongest))) {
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
