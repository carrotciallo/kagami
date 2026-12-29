// SPDX-License-Identifier: Apache-2.0
#pragma once

// An animation graph as a picture (RFC 0006 §4 ED6): the states as boxes, laid out by their
// distance from the first one, and the transitions as arrows. The owner makes the changes.

#include "labels.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

struct GraphNode {
    std::string name;
    std::string clips;
};
struct GraphArrow {
    std::optional<std::size_t> from; ///< None: any state.
    std::size_t to = 0;
};
struct GraphPicture {
    std::vector<GraphNode> states;
    std::vector<std::optional<GraphArrow>> transitions; ///< None where a state has no such name.
};
/// Of the text of an `*.animgraph.json`.
[[nodiscard]] GraphPicture graphOf(const std::string& text);
/// The column of each state: how many transitions lead there from the first one, at most
/// `columns` - 1. States that none leads to stand in the first column.
[[nodiscard]] std::vector<std::size_t> columnsOf(const GraphPicture& graph, std::size_t columns);

class GraphView {
public:
    /// Fills `parent`, which is a column with a height of its own.
    GraphView(render_2d::UiTree& tree, render_2d::UiNodeId parent, Language language);

    /// `selected` is a place in the document.
    void show(GraphPicture graph, std::string_view selected);
    /// The state that plays now, by its place in the list.
    void setLive(std::optional<std::size_t> state);

    struct Event {
        std::string place; ///< The state or transition that was pressed, or
        std::string from;  ///< the name of the state from which one was dragged onto
        std::string to;    ///< this one.
    };
    [[nodiscard]] std::optional<Event> handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(). True after a change.
    bool update();

private:
    struct Spot {
        float x = 0.0F;
        float y = 0.0F;
    };
    void build();
    void place(float width);
    void placeStates(float width);
    void placeArrows();
    [[nodiscard]] bool startsAnywhere() const;

    render_2d::UiTree* tree_;
    Language language_;
    GraphPicture graph_;
    std::string selected_;
    std::optional<std::size_t> live_;
    render_2d::UiNodeId view_;
    render_2d::UiNodeId canvas_; ///< In view_; made anew by build().
    std::vector<Spot> spots_;    ///< The corners of the states and, last, of "any state".
    float width_ = 0.0F;         ///< Of the canvas in logical pixels, at the last update().
    bool stale_ = true;
};

} // namespace kagami::editor
