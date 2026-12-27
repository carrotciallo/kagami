// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dock_layout.hpp"

#include <kagami/render_2d/ui.hpp>

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::widgets {

struct DockPanel {
    std::string id; ///< One word, as it stands in a saved layout.
    std::string title;
};

/// Panels around a center that the user moves by their tabs, and resizes by the gaps between them.
class Dock {
public:
    static constexpr float kHeader = 28.0F;

    /// `layout` has all of the panels.
    Dock(render_2d::UiTree& tree, render_2d::UiNodeId parent, std::string id,
         std::vector<DockPanel> panels, DockLayout layout);

    /// Holds what stands in the middle, below the floating panels.
    [[nodiscard]] render_2d::UiNodeId center() const { return center_; }
    /// Holds the content of a panel, which keeps its state wherever the panel goes.
    [[nodiscard]] render_2d::UiNodeId body(std::string_view panel) const;
    /// Whether the pointer is over the center, and over nothing in it.
    [[nodiscard]] bool overCenter() const;

    [[nodiscard]] const DockLayout& layout() const { return layout_; }
    /// `layout` has all of the panels.
    void setLayout(DockLayout layout);
    void setOpen(std::string_view panel, bool open);
    /// Otherwise the center has all of the room, and the owner places, paints and shows the bodies.
    void setDocked(bool docked);

    /// True if the event was for the frames of the panels.
    bool handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(), with its place in the parent. True if something moved.
    bool update(render_2d::UiRect area);

private:
    /// The frame of a group.
    struct Frame {
        std::vector<std::string> panels; ///< Of its open tabs.
        bool floating = false;
        std::size_t group = 0; ///< In layout_.
        render_2d::UiNodeId node;
        render_2d::UiNodeId header;
        std::array<render_2d::UiNodeId, 3> grips; ///< Right, bottom, corner; when it floats.
    };
    struct Bar {
        render_2d::UiNodeId node;
        DockLayout::Divider divider;
    };
    /// Of a divider or a floating frame.
    struct Drag {
        render_2d::UiRect start;
        render_2d::UiPoint moved;
    };
    struct Aim {
        DockTarget target;
        render_2d::UiRect preview;
    };

    [[nodiscard]] std::string idOf(std::string_view part, std::string_view panel) const;
    [[nodiscard]] const std::string& titleOf(std::string_view panel) const;
    [[nodiscard]] render_2d::UiRect room() const { return {0, 0, area_.width, area_.height}; }
    void addFrame(Frame& frame) const;
    /// Keeps the frames of the same panels, so that a press on one of them goes on.
    void syncFrames(const DockLayout::Places& places);
    void syncBars(const DockLayout::Places& places);
    void placeFrame(const Frame& frame, const DockLayout::PlacedGroup& place) const;
    void order() const;
    void arrange();

    bool handleBar(const render_2d::UiEvent& event, render_2d::UiNodeId node);
    bool handleFrame(const render_2d::UiEvent& event, render_2d::UiNodeId node);
    bool handleTab(const render_2d::UiEvent& event);
    void dragFloat(const Frame& frame, render_2d::UiNodeId node, const render_2d::UiValue& way);
    void raiseAround(render_2d::UiNodeId node);

    /// Where the carried panel would go.
    [[nodiscard]] std::optional<Aim> aim() const;
    [[nodiscard]] std::optional<Aim> aimAtGroup(const DockLayout::PlacedGroup& place,
                                                render_2d::UiPoint at) const;
    [[nodiscard]] Aim aimInto(const DockLayout::PlacedGroup& place, render_2d::UiPoint at) const;
    /// Beside `rect`, if the pointer is near one of its sides.
    [[nodiscard]] std::optional<Aim> aimBeside(std::size_t node, const render_2d::UiRect& rect,
                                               render_2d::UiPoint at) const;
    /// Of the group that the carried panel comes from.
    [[nodiscard]] render_2d::UiRect carriedRect() const;
    bool showPreview();

    render_2d::UiTree* tree_;
    std::string id_;
    std::vector<DockPanel> panels_;
    DockLayout layout_;
    render_2d::UiNodeId host_;
    render_2d::UiNodeId center_;
    render_2d::UiNodeId preview_;
    std::vector<render_2d::UiNodeId> bodies_; ///< In the order of panels_.
    std::vector<Frame> frames_;               ///< In paint order.
    std::vector<Bar> bars_;
    DockLayout::Places places_; ///< Of the last arrange().
    render_2d::UiRect area_;
    std::optional<Drag> drag_;
    std::string carried_; ///< The panel whose tab the pointer carries.
    std::optional<render_2d::UiRect> shownPreview_;
    bool docked_ = true;
    bool dirty_ = true;
};

} // namespace kagami::widgets
