// SPDX-License-Identifier: Apache-2.0
#pragma once

// The components that show data, filled with samples, to judge the look and for picture tests.

#include "floating.hpp"
#include "graph.hpp"
#include "properties.hpp"
#include "table.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace kagami::widgets {

class DataGallery {
public:
    /// Nodes of a tree with this page and nothing else, at most, in a window of 4K at scale 1.
    static constexpr std::uint32_t kNodes = 2560;
    static constexpr std::size_t kAssets = 10'000;

    /// `parent` gives it the size. Messages come from those of the page.
    DataGallery(render_2d::UiTree& tree, render_2d::UiNodeId parent, Toasts& toasts);
    void handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(). True if something changed by itself.
    bool update();
    /// Puts a sample of `milliseconds` into the graph.
    void push(float milliseconds);

private:
    struct Asset {
        std::string name;
        std::string kind;
        std::uint64_t bytes = 0;
    };
    void handleTree(const Table::Event& event);
    void showAssets();
    void showProperties();
    void edit(const PropertyEdit& edit);

    Toasts* toasts_;
    std::vector<Asset> assets_;
    std::vector<PropertySection> defaults_;
    std::vector<PropertySection> properties_;
    render_2d::UiNodeId page_;
    render_2d::UiNodeId lists_;
    render_2d::UiNodeId details_;
    Table outliner_;
    Table table_;
    PropertyGrid grid_;
    Graph graph_;
};

} // namespace kagami::widgets
