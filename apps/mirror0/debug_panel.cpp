// SPDX-License-Identifier: Apache-2.0
#include "debug_panel.hpp"

#include "kit.hpp"

#include <kagami/core/log.hpp>

#include <string>
#include <variant>

namespace kagami::mirror0 {
namespace {

namespace ui = render_2d;
using widgets::Kit;

constexpr std::string_view kPanel = "statistics";
constexpr std::uint32_t kNodes = 2048; ///< For a table as high as a window of 4K.

widgets::DockLayout floating() {
    widgets::DockLayout layout;
    layout.dock(std::string(kPanel), widgets::DockFloat{.rect = {16, 16, 400, 640}});
    return layout;
}

} // namespace

DebugPanel::DebugPanel(const ui::FontLibrary& fonts, std::span<const ui::FontId> chain,
                       ui::FontId numbers)
    : tree_(fonts, chain, kNodes, numbers), root_(Kit(tree_).add({}, {.id = "root"})),
      dock_(tree_, root_, "debug", {{.id = std::string(kPanel), .title = "Mirror-0"}}, floating()),
      statistics_(tree_, dock_.body(kPanel), std::string(kPanel), "Frame") {
    tree_.setPointerFocusRing(false);
    dock_.setOpen(kPanel, false);
    // KagamiCheckStrip.cmake looks for this text.
    logInfo("mirror0: F3 shows the debug panel");
}

bool DebugPanel::visible() const {
    return dock_.layout().isOpen(kPanel);
}

bool DebugPanel::route(const platform::WindowEventPayload& event) {
    const auto* key = std::get_if<platform::KeyEvent>(&event);
    if (key != nullptr && key->key == platform::KeyCode::F3) {
        if (key->pressed) {
            dock_.setOpen(kPanel, !visible());
            statistics_.refresh();
        }
        return true;
    }
    if (tree_.route(event)) {
        return true;
    }
    // Presses and the wheel do not reach the camera through the panel; releases do, for a look that
    // started over the scene.
    const auto* button = std::get_if<platform::MouseButtonEvent>(&event);
    const bool acts = (button != nullptr && button->pressed) ||
                      std::holds_alternative<platform::ScrollEvent>(event);
    return acts && visible() && tree_.hovered().isValid() && tree_.hovered() != root_ &&
           !dock_.overCenter();
}

void DebugPanel::handleEvents() {
    for (const ui::UiEvent& event : tree_.takeEvents()) {
        if (!dock_.handle(event)) {
            statistics_.handle(event);
        }
    }
}

bool DebugPanel::update(const renderer::GpuStats& stats, double timestampPeriodNs,
                        platform::ResizeEvent viewport, float seconds) {
    statistics_.push(seconds * 1e3F);
    handleEvents();
    const bool shown = visible();
    if (shown) {
        statistics_.update(stats, timestampPeriodNs, seconds);
    }
    dock_.update({0, 0, static_cast<float>(viewport.width / viewport.scale),
                  static_cast<float>(viewport.height / viewport.scale)});
    tree_.advance(seconds);
    tree_.layout(viewport);
    return shown;
}

} // namespace kagami::mirror0
