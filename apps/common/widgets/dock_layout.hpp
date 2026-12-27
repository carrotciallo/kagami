// SPDX-License-Identifier: Apache-2.0
#pragma once

// Where docked and floating panels stand, without any node.

#include <kagami/core/error.hpp>
#include <kagami/render_2d/ui_layout.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace kagami::widgets {

enum class DockSide : std::uint8_t { Left, Right, Top, Bottom };

/// Beside all of the docked panels.
struct DockEdge {
    DockSide side{};
    float size = 0.0F;
};
/// Beside a docked group or the center.
struct DockBeside {
    std::size_t node = 0;
    DockSide side{};
    float size = 0.0F;
};
/// Into a group, before its tab `index`.
struct DockInto {
    std::size_t node = 0;
    std::size_t index = 0;
};
/// Above the docked panels.
struct DockFloat {
    render_2d::UiRect rect;
};
using DockTarget = std::variant<DockEdge, DockBeside, DockInto, DockFloat>;

/// Panels in groups with tabs around a center, which is for what the panels work on. Lengths are
/// logical pixels. Every change of the structure gives the nodes new numbers.
class DockLayout {
public:
    static constexpr float kGap = 4.0F; ///< Between two docked groups.
    static constexpr float kLeast = 80.0F;

    struct Tab {
        std::string panel;
        bool open = true; ///< A closed panel keeps its place.
    };
    struct Group {
        std::vector<Tab> tabs;
        std::size_t active = 0; ///< An open tab, if there is one.
        [[nodiscard]] std::size_t openTabs() const;
        /// Brings an open tab to the front, if there is one.
        void fixActive();
    };
    struct PlacedGroup {
        std::size_t node = 0;
        render_2d::UiRect rect;
        bool floating = false;
    };
    /// Between two docked neighbors.
    struct Divider {
        std::size_t before = 0;
        std::size_t after = 0;
        render_2d::UiDirection direction{}; ///< In which it moves.
        render_2d::UiRect rect;
    };
    struct Places {
        render_2d::UiRect center;
        std::vector<PlacedGroup> groups; ///< In paint order, the floating ones last.
        std::vector<Divider> dividers;
    };

    /// Only the center.
    DockLayout();
    /// Reads what save() wrote. Panels that are not in `panels` are left out, and those that the
    /// text does not have stand closed at the right.
    [[nodiscard]] static Result<DockLayout> parse(std::string_view text,
                                                  std::span<const std::string> panels);
    [[nodiscard]] std::string save() const;

    /// Of the center.
    [[nodiscard]] std::size_t center() const;
    [[nodiscard]] const Group& group(std::size_t node) const;
    /// None if the layout does not have the panel.
    [[nodiscard]] std::optional<std::size_t> groupOf(std::string_view panel) const;
    [[nodiscard]] bool isOpen(std::string_view panel) const;
    /// Closed panels take no room, and neither do groups without an open one.
    [[nodiscard]] Places place(render_2d::UiRect area) const;

    /// Adds a panel or takes it to another place, open and in front.
    void dock(const std::string& panel, const DockTarget& target);
    /// An opened panel comes to the front of its group.
    void setOpen(std::string_view panel, bool open);
    /// Takes the sizes that everything has in `area`, for a change that starts from them.
    void settle(render_2d::UiRect area);
    /// Returns how far the divider went; its neighbors keep some room. Needs settle().
    float moveDivider(const Divider& divider, float distance);
    void setFloat(std::size_t node, render_2d::UiRect rect);
    /// Puts a floating group above the others.
    void raise(std::size_t node);

private:
    struct Center {};
    struct Split {
        render_2d::UiDirection direction{};
        std::vector<std::size_t> children;
    };
    struct Node {
        /// In the direction of the split that holds it; 0 takes what the others leave, as does
        /// a node with the center in it.
        float size = 0.0F;
        std::variant<Center, Group, Split> content;
    };
    struct Float {
        std::size_t node = 0;
        render_2d::UiRect rect;
    };
    /// What each node has in it.
    struct Traits {
        std::vector<bool> shown;
        std::vector<bool> center;
    };
    struct Measured;
    struct Reader;

    /// Every node that is in use, parents before their children.
    [[nodiscard]] std::vector<std::size_t> order() const;
    [[nodiscard]] Traits traits() const;
    [[nodiscard]] Measured measure(render_2d::UiRect area) const;
    void placeSplit(std::size_t node, const Traits& traits, Measured& out) const;
    void insertBeside(std::size_t node, DockSide side, float size, std::size_t added);
    std::size_t add(float size, std::variant<Center, Group, Split> content);
    /// Drops what is empty, joins what goes the same way and numbers the nodes again.
    void tidy();
    void simplify(std::size_t node);

    std::vector<Node> nodes_;
    std::size_t root_ = 0;
    std::vector<Float> floats_; ///< The last one is on top.
};

} // namespace kagami::widgets
