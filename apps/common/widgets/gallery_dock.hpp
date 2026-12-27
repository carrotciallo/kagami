// SPDX-License-Identifier: Apache-2.0
#pragma once

// Docked and floating panels with samples in them, to judge the feel and for picture tests.

#include "dock.hpp"
#include "fields.hpp"
#include "floating.hpp"

#include <kagami/render_2d/ui.hpp>

#include <string>

namespace kagami::widgets {

class DockGallery {
public:
    /// Nodes of a tree with this page and nothing else, at most.
    static constexpr std::uint32_t kNodes = 256;

    /// `parent` gives it the size. Messages come from those of the page.
    DockGallery(render_2d::UiTree& tree, render_2d::UiNodeId parent, Toasts& toasts);
    void handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(). True if something moved.
    bool update(double scale);
    [[nodiscard]] const Dock& dock() const { return dock_; }

private:
    void addPanels();
    void restore();

    render_2d::UiTree* tree_;
    Toasts* toasts_;
    render_2d::UiNodeId parent_;
    Dock dock_;
    SearchField search_;
    std::string saved_;
};

} // namespace kagami::widgets
