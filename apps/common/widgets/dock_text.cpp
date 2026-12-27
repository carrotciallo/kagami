// SPDX-License-Identifier: Apache-2.0
// Docked panels as text: one node a line, parents before their children.
//
//   kagami-dock 1
//   row <size> <children>
//   column <size> <children>
//   center <size>
//   group <size> <active tab> <panel>...      "-" before the name of a closed panel
//   float <x> <y> <width> <height>            the group in the next line floats there
#include "dock_layout.hpp"
#include "parse_number.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <ranges>
#include <utility>

namespace kagami::widgets {
namespace {

constexpr std::string_view kTitle = "kagami-dock 1";
constexpr float kReturnSize = 280.0F; ///< Of panels that a text does not have.

std::unexpected<Error> broken(std::string_view line) {
    return makeError(ErrorCode::InvalidArgument,
                     std::format("not a layout of docked panels: '{}'", line));
}

std::vector<std::string_view> cut(std::string_view text, char at) {
    std::vector<std::string_view> out;
    for (const auto part : text | std::views::split(at)) {
        if (!part.empty()) {
            out.emplace_back(part.begin(), part.end());
        }
    }
    return out;
}

/// A length in logical pixels.
std::optional<float> lengthIn(std::string_view word) {
    const auto value = app::parseNumber<float>(word);
    return value && std::isfinite(*value) && *value >= 0.0F ? value : std::nullopt;
}

std::optional<render_2d::UiRect> rectIn(std::span<const std::string_view> words) {
    std::vector<float> values;
    for (const std::string_view word : words) {
        if (const auto value = lengthIn(word)) {
            values.push_back(*value);
        }
    }
    return words.size() == 4 && values.size() == 4
               ? std::optional(render_2d::UiRect{values[0], values[1], values[2], values[3]})
               : std::nullopt;
}

} // namespace

std::string DockLayout::save() const {
    std::string out = std::format("{}\n", kTitle);
    for (const std::size_t i : order()) {
        const Node& node = nodes_[i];
        const auto floating = std::ranges::find(floats_, i, &Float::node);
        if (floating != floats_.end()) {
            const auto& rect = floating->rect;
            std::format_to(std::back_inserter(out), "float {} {} {} {}\n", rect.x, rect.y,
                           rect.width, rect.height);
        }
        if (const auto* split = std::get_if<Split>(&node.content)) {
            const bool row = split->direction == render_2d::UiDirection::Row;
            std::format_to(std::back_inserter(out), "{} {} {}\n", row ? "row" : "column", node.size,
                           split->children.size());
        } else if (const auto* group = std::get_if<Group>(&node.content)) {
            std::format_to(std::back_inserter(out), "group {} {}", node.size, group->active);
            for (const Tab& tab : group->tabs) {
                std::format_to(std::back_inserter(out), " {}{}", tab.open ? "" : "-", tab.panel);
            }
            out += '\n';
        } else {
            std::format_to(std::back_inserter(out), "center {}\n", node.size);
        }
    }
    return out;
}

struct DockLayout::Reader {
    using Words = std::span<const std::string_view>;
    struct Open {
        std::size_t split = 0;
        std::size_t left = 0; ///< Children to come.
    };
    std::span<const std::string> panels;
    DockLayout out;
    std::vector<Open> open;
    std::vector<std::string_view> seen;
    std::optional<render_2d::UiRect> floating; ///< Where the next group stands.
    std::size_t centers = 0;

    std::optional<Group> group(Words words) {
        const auto active =
            words.empty() ? std::nullopt : app::parseNumber<std::size_t>(words.front());
        if (!active) {
            return std::nullopt;
        }
        Group read;
        for (std::size_t i = 1; i < words.size(); ++i) {
            const bool closed = words[i].starts_with('-');
            const std::string_view name = words[i].substr(closed ? 1 : 0);
            if (std::ranges::contains(seen, name)) {
                return std::nullopt;
            }
            seen.push_back(name);
            if (std::ranges::contains(panels, name)) {
                read.active = i - 1 == *active ? read.tabs.size() : read.active;
                read.tabs.push_back({.panel = std::string(name), .open = !closed});
            }
        }
        read.fixActive();
        return read;
    }

    std::optional<Split> split(Words words) {
        const std::size_t count =
            words.size() == 3 ? app::parseNumber<std::size_t>(words[2]).value_or(0) : 0;
        if (count == 0) {
            return std::nullopt;
        }
        open.push_back({.split = out.nodes_.size(), .left = count});
        return Split{.direction = words[0] == "row" ? render_2d::UiDirection::Row
                                                    : render_2d::UiDirection::Column,
                     .children = {}};
    }

    /// Adds the node to the split that waits for it.
    void link() {
        if (!open.empty()) {
            std::get<Split>(out.nodes_[open.back().split].content)
                .children.push_back(out.nodes_.size());
            --open.back().left;
        }
        while (!open.empty() && open.back().left == 0) {
            open.pop_back();
        }
    }

    [[nodiscard]] bool line(Words words) {
        const bool docked = out.nodes_.empty() || !open.empty();
        if (words.size() < 2 || docked == floating.has_value()) {
            // Between the groups that float, only their places may come.
            if (words.empty() || words[0] != "float" || docked) {
                return false;
            }
            floating = rectIn(words.subspan(1));
            return floating.has_value();
        }
        const auto size = lengthIn(words[1]);
        if (!size || (floating && words[0] != "group")) {
            return false;
        }
        const std::size_t node = out.nodes_.size();
        link();
        std::optional<std::variant<Center, Group, Split>> content;
        if (words[0] == "group") {
            content = group(words.subspan(2));
        } else if (words[0] == "center" && words.size() == 2) {
            ++centers;
            content = Center{};
        } else if (words[0] == "row" || words[0] == "column") {
            content = split(words);
        }
        if (!content) {
            return false;
        }
        out.nodes_.push_back({.size = *size, .content = std::move(*content)});
        if (const auto rect = std::exchange(floating, {})) {
            out.floats_.push_back({.node = node, .rect = *rect});
        }
        return true;
    }
};

Result<DockLayout> DockLayout::parse(std::string_view text, std::span<const std::string> panels) {
    const auto lines = cut(text, '\n');
    if (lines.empty() || lines.front() != kTitle) {
        return broken(lines.empty() ? "" : lines.front());
    }
    Reader reader{.panels = panels};
    reader.out.nodes_.clear();
    for (const std::string_view line : lines | std::views::drop(1)) {
        if (!reader.line(cut(line, ' '))) {
            return broken(line);
        }
    }
    if (reader.centers != 1 || !reader.open.empty() || reader.floating) {
        return broken("it is incomplete");
    }
    DockLayout out = std::move(reader.out);
    out.tidy();
    for (const std::string& panel : panels) {
        if (!out.groupOf(panel)) {
            out.dock(panel, DockEdge{.side = DockSide::Right, .size = kReturnSize});
            out.setOpen(panel, false);
        }
    }
    return out;
}

} // namespace kagami::widgets
