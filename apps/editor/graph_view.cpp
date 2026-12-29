// SPDX-License-Identifier: Apache-2.0
#include "graph_view.hpp"

#include "json_document.hpp"
#include "json_text.hpp"
#include "kit.hpp"
#include "parse_number.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

namespace kagami::editor {
namespace {

namespace theme = widgets::theme;
namespace ui = render_2d;
using ui::UiEventKind;
using widgets::Kit;

constexpr float kWidth = 132.0F; ///< Of a state.
constexpr float kHeight = 40.0F;
constexpr float kGapX = 56.0F; ///< At least, between two columns.
constexpr float kGapY = 26.0F;
constexpr float kMargin = 16.0F;
constexpr float kHandle = 12.0F; ///< Of an arrow.
constexpr std::string_view kState = "graph-state-";
constexpr std::string_view kArrow = "graph-arrow-";
constexpr std::string_view kCarried = "graph-state";

[[nodiscard]] std::string textAt(const std::string& text, const std::string& place) {
    return fromJsonString(jsonAt(text, place).value_or("")).value_or("");
}

[[nodiscard]] std::size_t sizeAt(const std::string& text, const std::string& place) {
    return namesIn(jsonAt(text, place).value_or("[]")).size();
}

[[nodiscard]] std::string clipsOf(const std::string& state) {
    std::string out = textAt(state, "/clip");
    for (std::size_t i = 0; i < sizeAt(state, "/blend/clips"); ++i) {
        out += (out.empty() ? "" : ", ") + textAt(state, std::format("/blend/clips/{}/clip", i));
    }
    return out;
}

/// Where the line from the middle of a state in the direction (x, y) leaves it.
[[nodiscard]] float reach(float x, float y) {
    const float across = std::abs(x) > 0.0F ? kWidth / 2.0F / std::abs(x) : kWidth;
    const float along = std::abs(y) > 0.0F ? kHeight / 2.0F / std::abs(y) : kWidth;
    return std::min(across, along);
}

[[nodiscard]] std::optional<std::size_t> numberOf(std::string_view id, std::string_view prefix) {
    return id.starts_with(prefix) ? app::parseNumber<std::size_t>(id.substr(prefix.size()))
                                  : std::nullopt;
}

} // namespace

GraphPicture graphOf(const std::string& text) {
    GraphPicture out;
    const std::size_t states = sizeAt(text, "/states");
    out.states.reserve(states);
    for (std::size_t i = 0; i < states; ++i) {
        const std::string state = jsonAt(text, std::format("/states/{}", i)).value_or("{}");
        out.states.push_back({.name = textAt(state, "/name"), .clips = clipsOf(state)});
    }
    const std::size_t transitions = sizeAt(text, "/transitions");
    out.transitions.reserve(transitions);
    for (std::size_t i = 0; i < transitions; ++i) {
        const std::string place = std::format("/transitions/{}", i);
        const std::string start = textAt(text, place + "/from");
        const auto from = std::ranges::find(out.states, start, &GraphNode::name);
        const auto to =
            std::ranges::find(out.states, textAt(text, place + "/to"), &GraphNode::name);
        if (to == out.states.end() || (from == out.states.end() && start != "*")) {
            out.transitions.emplace_back(std::nullopt);
            continue;
        }
        GraphArrow arrow{.to = static_cast<std::size_t>(to - out.states.begin())};
        if (from != out.states.end()) {
            arrow.from = static_cast<std::size_t>(from - out.states.begin());
        }
        out.transitions.emplace_back(arrow);
    }
    return out;
}

std::vector<std::size_t> columnsOf(const GraphPicture& graph, std::size_t columns) {
    std::vector<std::size_t> out(graph.states.size(), 0);
    std::vector<bool> reached(graph.states.size(), false);
    std::vector<std::size_t> next;
    if (!out.empty()) {
        next.push_back(0);
        reached[0] = true;
    }
    for (std::size_t depth = 1; !next.empty(); ++depth) {
        const std::vector<std::size_t> now = std::exchange(next, {});
        for (const auto& arrow : graph.transitions) {
            if (arrow && arrow->from && std::ranges::contains(now, *arrow->from) &&
                !reached[arrow->to]) {
                reached[arrow->to] = true;
                out[arrow->to] = std::min(depth, columns - 1);
                next.push_back(arrow->to);
            }
        }
    }
    return out;
}

GraphView::GraphView(ui::UiTree& tree, ui::UiNodeId parent, Language language)
    : tree_(&tree), language_(language),
      view_(Kit(tree).add(parent, {.kind = ui::UiKind::Scroll,
                                   .id = "graph-view",
                                   .style = {.grow = 1},
                                   .paint = {.fill = theme::kField, .thumb = theme::kThumb}})) {}

bool GraphView::startsAnywhere() const {
    return std::ranges::any_of(graph_.transitions,
                               [](const auto& arrow) { return arrow && !arrow->from; });
}

void GraphView::show(GraphPicture graph, std::string_view selected) {
    const bool kept = canvas_.isValid() && graph.states.size() == graph_.states.size() &&
                      graph.transitions.size() == graph_.transitions.size();
    graph_ = std::move(graph);
    selected_ = selected;
    stale_ = true;
    if (!kept) {
        build();
    }
}

void GraphView::setLive(std::optional<std::size_t> state) {
    stale_ = stale_ || live_ != state;
    live_ = state;
}

void GraphView::build() {
    Kit kit(*tree_);
    if (canvas_.isValid()) {
        tree_->remove(canvas_);
    }
    canvas_ = kit.add(view_, {.id = "graph-canvas"});
    const auto box = [&](const std::string& id, ui::UiKind kind) {
        const bool state = kind == ui::UiKind::Button;
        const auto node = kit.add(canvas_, {.kind = kind,
                                            .id = id,
                                            .style = {.paddingX = 8,
                                                      .mainAlign = ui::UiAlign::Center,
                                                      .crossAlign = ui::UiAlign::Center,
                                                      .absolute = ui::UiRect{}},
                                            .carries = state ? std::string(kCarried) : "",
                                            .accepts = state ? std::string(kCarried) : ""});
        kit.add(node, {.kind = ui::UiKind::Text,
                       .id = id + "-name",
                       .textStyle = {theme::kPrimary, theme::kFont},
                       .maxLines = 1});
        return node;
    };
    for (std::size_t i = 0; i < graph_.states.size(); ++i) {
        const std::string id = std::format("{}{}", kState, i);
        kit.add(box(id, ui::UiKind::Button), {.kind = ui::UiKind::Text,
                                              .id = id + "-clips",
                                              .textStyle = {theme::kSecondary, theme::kNumberFont},
                                              .maxLines = 1});
    }
    box("graph-any", ui::UiKind::Box);
    tree_->setText(tree_->find("graph-any-name"), say(language_, "Any state", "任意状态"));
    for (std::size_t i = 0; i < graph_.transitions.size(); ++i) {
        kit.add(canvas_, {.kind = ui::UiKind::Button,
                          .id = std::format("{}{}", kArrow, i),
                          .style = {.absolute = ui::UiRect{}}});
    }
}

void GraphView::placeStates(float width) {
    const float room = width - (2.0F * kMargin);
    const auto fit = static_cast<std::size_t>(std::max((room + kGapX) / (kWidth + kGapX), 1.0F));
    const std::vector<std::size_t> columns = columnsOf(graph_, fit);
    const std::size_t used = columns.empty() ? 1 : std::ranges::max(columns) + 1;
    // Wide panels do not pull a small graph apart.
    const float step = std::min(kWidth + (3.0F * kGapX),
                                used < 2 ? 0.0F : (room - kWidth) / static_cast<float>(used - 1));
    std::vector<std::size_t> rows(used, 0);
    spots_.clear();
    const auto put = [&](std::size_t column) {
        // Every other column stands lower, so that arrows over it miss its states.
        const float lower = column % 2 == 1 ? (kHeight + kGapY) / 2.0F : 0.0F;
        spots_.push_back(
            {.x = kMargin + (static_cast<float>(column) * step),
             .y = kMargin + lower + (static_cast<float>(rows[column]++) * (kHeight + kGapY))});
    };
    std::ranges::for_each(columns, put);
    if (startsAnywhere()) {
        put(0);
    }
    float height = 0.0F;
    for (const Spot& spot : spots_) {
        height = std::max(height, spot.y + kHeight + kMargin);
    }
    tree_->setStyle(canvas_, {.minHeight = height});
}

void GraphView::placeArrows() {
    std::vector<ui::UiLine> lines;
    for (std::size_t i = 0; i < graph_.transitions.size(); ++i) {
        const auto handle = tree_->find(std::format("{}{}", kArrow, i));
        const auto& arrow = graph_.transitions[i];
        tree_->setShown(handle, arrow.has_value());
        if (!arrow) {
            continue;
        }
        const Spot& from = arrow->from ? spots_[*arrow->from] : spots_.back();
        const Spot& to = spots_[arrow->to];
        const float length = std::max(std::hypot(to.x - from.x, to.y - from.y), 1.0F);
        const float x = (to.x - from.x) / length;
        const float y = (to.y - from.y) / length;
        // Beside the arrow that leads back.
        constexpr float kAside = 7.0F;
        const float startX = from.x + (kWidth / 2.0F) - (y * kAside);
        const float startY = from.y + (kHeight / 2.0F) + (x * kAside);
        const float edge = std::min(reach(x, y), length / 2.0F);
        const float endX = startX + (x * (length - edge));
        const float endY = startY + (y * (length - edge));
        const bool chosen = selected_.starts_with(std::format("/transitions/{}", i)) &&
                            json_place::parentOf(selected_) == "/transitions";
        const std::uint32_t color = chosen ? theme::kAccent : theme::kSecondary;
        const auto line = [&](float x0, float y0, float x1, float y1) {
            lines.push_back({.fromX = x0,
                             .fromY = y0,
                             .toX = x1,
                             .toY = y1,
                             .color = color,
                             .width = chosen ? 2.0F : 1.5F});
        };
        line(startX + (x * edge), startY + (y * edge), endX, endY);
        constexpr float kHead = 7.0F;
        line(endX, endY, endX - (kHead * (x + (y * 0.6F))), endY - (kHead * (y - (x * 0.6F))));
        line(endX, endY, endX - (kHead * (x - (y * 0.6F))), endY - (kHead * (y + (x * 0.6F))));
        // Nearer to its start, apart from that of the arrow back.
        const float middle = edge + ((length - (2.0F * edge)) * 0.42F);
        tree_->setStyle(handle, {.absolute = ui::UiRect{startX + (x * middle) - (kHandle / 2.0F),
                                                        startY + (y * middle) - (kHandle / 2.0F),
                                                        kHandle, kHandle}});
        tree_->setPaint(handle, {.fill = chosen ? theme::kAccent : theme::kThumb,
                                 .border = theme::kSecondary,
                                 .radius = kHandle / 2.0F,
                                 .borderWidth = 1.0F});
    }
    tree_->setLines(canvas_, std::move(lines));
}

void GraphView::place(float width) {
    placeStates(width);
    const auto put = [&](ui::UiNodeId node, const Spot& spot) {
        tree_->setStyle(node, {.paddingX = 8,
                               .mainAlign = ui::UiAlign::Center,
                               .crossAlign = ui::UiAlign::Center,
                               .absolute = ui::UiRect{spot.x, spot.y, kWidth, kHeight}});
    };
    for (std::size_t i = 0; i < graph_.states.size(); ++i) {
        const std::string id = std::format("{}{}", kState, i);
        const std::string at = std::format("/states/{}", i);
        const bool chosen = selected_ == at || selected_.starts_with(at + "/");
        put(tree_->find(id), spots_[i]);
        tree_->setPaint(tree_->find(id), {.fill = live_ == i ? theme::kSelected : theme::kRaised,
                                          .border = chosen ? theme::kAccent : theme::kEdge,
                                          .radius = 6.0F,
                                          .borderWidth = chosen ? 2.0F : 1.0F});
        tree_->setText(tree_->find(id + "-name"), graph_.states[i].name);
        tree_->setText(tree_->find(id + "-clips"), graph_.states[i].clips);
    }
    const auto any = tree_->find("graph-any");
    tree_->setShown(any, startsAnywhere());
    put(any, spots_.empty() ? Spot{} : spots_.back());
    tree_->setPaint(any, {.fill = theme::kPanel,
                          .border = theme::kSecondary,
                          .radius = kHeight / 2.0F,
                          .borderWidth = 1.0F});
    placeArrows();
}

bool GraphView::update() {
    const auto rect = tree_->rect(view_);
    if (!rect || rect->width <= 0.0F) {
        return false;
    }
    const float width = rect->width / tree_->scale();
    if (!stale_ && width == width_) {
        return false;
    }
    stale_ = false;
    width_ = width;
    place(width);
    return true;
}

std::optional<GraphView::Event> GraphView::handle(const ui::UiEvent& event) {
    const auto state = numberOf(event.id, kState);
    if (state && event.kind == UiEventKind::Drop) {
        const auto from = numberOf(std::get<std::string>(event.value), kState);
        if (!from || *from == *state) {
            return std::nullopt;
        }
        return Event{.from = graph_.states[*from].name, .to = graph_.states[*state].name};
    }
    if (event.kind != UiEventKind::Activate) {
        return std::nullopt;
    }
    if (state) {
        return Event{.place = std::format("/states/{}", *state)};
    }
    if (const auto arrow = numberOf(event.id, kArrow)) {
        return Event{.place = std::format("/transitions/{}", *arrow)};
    }
    return std::nullopt;
}

} // namespace kagami::editor
