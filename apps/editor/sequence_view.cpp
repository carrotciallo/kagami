// SPDX-License-Identifier: Apache-2.0
#include "sequence_view.hpp"

#include "cook_timeline.hpp"
#include "icons.hpp"
#include "json_text.hpp"
#include "kit.hpp"
#include "parse_number.hpp"

#include <kagami/core/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <functional>
#include <limits>
#include <span>
#include <utility>

namespace kagami::editor {
namespace {

namespace icons = widgets::icons;
namespace theme = widgets::theme;
namespace ui = render_2d;
using ui::UiEventKind;
using widgets::Kit;

constexpr float kLabel = 150.0F;
constexpr float kLane = 26.0F;
constexpr float kOpenLane = 64.0F; ///< Of the selected one, for its curves.
constexpr float kKey = 11.0F;
constexpr std::size_t kSamples = 160; ///< Of a curve.
constexpr std::string_view kKeyId = "sequence-key";
constexpr std::string_view kNowId = "sequence-now";
constexpr std::string_view kTrackId = "sequence-track";

[[nodiscard]] double numberAt(const std::string& text, const std::string& place) {
    return app::parseNumber<double>(jsonAt(text, place).value_or("0")).value_or(0.0);
}

/// `value` gives one at a time, or none.
[[nodiscard]] std::optional<ui::UiPlot>
curve(double duration, std::uint32_t color,
      const std::function<std::optional<double>(double)>& value) {
    std::vector<float> samples;
    samples.reserve(kSamples);
    for (std::size_t i = 0; i < kSamples; ++i) {
        const auto now = value(duration * static_cast<double>(i) / (kSamples - 1));
        if (!now) {
            return std::nullopt;
        }
        samples.push_back(static_cast<float>(*now));
    }
    const auto [low, high] = std::ranges::minmax(samples);
    constexpr float kEdge = 0.12F; // Free above and below.
    for (float& sample : samples) {
        const float part = high > low ? (sample - low) / (high - low) : 0.5F;
        sample = kEdge + (part * (1.0F - (2.0F * kEdge)));
    }
    return ui::UiPlot{.values = std::move(samples), .color = color, .width = 1.25F};
}

void add(std::vector<ui::UiPlot>& curves, std::optional<ui::UiPlot> next) {
    if (next) {
        curves.push_back(std::move(*next));
    }
}

[[nodiscard]] std::vector<ui::UiPlot> curvesOf(const runtime::Timeline& timeline,
                                               std::span<const runtime::Timeline::Placement> keys) {
    std::vector<ui::UiPlot> out;
    const auto part = [&](std::uint32_t color, double Vec3d::* axis) {
        add(out, curve(timeline.duration, color, [&](double time) {
                const auto position = runtime::sample(keys, time).position;
                return position ? std::optional((*position).*axis) : std::nullopt;
            }));
    };
    if (!keys.empty()) {
        part(theme::kAxisX, &Vec3d::x);
        part(theme::kAxisY, &Vec3d::y);
        part(theme::kAxisZ, &Vec3d::z);
    }
    return out;
}

[[nodiscard]] std::vector<ui::UiPlot> curvesOf(const runtime::Timeline& timeline,
                                               std::span<const runtime::Timeline::Lens> keys) {
    using Lens = runtime::Timeline::Lens;
    std::vector<ui::UiPlot> out;
    const auto part = [&](std::uint32_t color, std::optional<float> Lens::* member) {
        add(out, curve(timeline.duration, color, [&](double time) -> std::optional<double> {
                return runtime::sample(keys, time).*member;
            }));
    };
    if (!keys.empty()) {
        part(theme::kAccent, &Lens::verticalFov);
        part(theme::kAxisZ, &Lens::focusDistance);
        part(theme::kAxisY, &Lens::ev100);
    }
    return out;
}

void addCurves(SequenceLanes& lanes, const std::string& text) {
    const auto timeline = json::read(text).and_then(
        [](const auto& doc) { return cooker::parseTimeline(yyjson_doc_get_root(doc.get())); });
    if (!timeline) {
        return;
    }
    for (std::size_t i = 0; i < timeline->tracks.size(); ++i) {
        const runtime::Timeline::Track& track = timeline->tracks[i];
        const auto give = [&](std::string_view list, std::vector<ui::UiPlot> curves) {
            const auto lane = std::ranges::find(lanes.lanes, std::format("/tracks/{}/{}", i, list),
                                                &SequenceLane::place);
            if (lane != lanes.lanes.end()) {
                lane->curves = std::move(curves);
            }
        };
        give("transform", curvesOf(*timeline, track.placements));
        give("lens", curvesOf(*timeline, track.lenses));
    }
}

/// The next number above that is 1, 2 or 5 times a power of ten.
[[nodiscard]] double roundUp(double value) {
    const double unit = std::pow(10.0, std::floor(std::log10(value)));
    for (const double step : {1.0, 2.0, 5.0}) {
        if (value <= step * unit) {
            return step * unit;
        }
    }
    return 10.0 * unit;
}

/// In the track, which is its parent.
[[nodiscard]] ui::UiStyle placed(ui::UiRect rect) {
    return {.absolute = rect};
}

} // namespace

SequenceLanes lanesOf(std::span<const DocumentRow> rows, const std::string& text) {
    SequenceLanes out{.duration = numberAt(text, "/duration")};
    std::vector<std::string> titles; // Of the rows that a row is within.
    for (const DocumentRow& row : rows) {
        titles.resize(row.level);
        const auto time = jsonAt(text, row.place + "/time");
        if (time && !out.lanes.empty()) {
            const std::size_t name = row.title.find("  ");
            out.lanes.back().keys.push_back(
                {.place = row.place,
                 .title = name == std::string::npos ? "" : row.title.substr(name + 2),
                 .time = app::parseNumber<double>(*time).value_or(0.0)});
        } else if (jsonAt(text, row.place).value_or("").starts_with('[') &&
                   row.place != "/tracks") {
            const std::string list = row.title.substr(0, row.title.rfind(" ("));
            out.lanes.push_back(
                {.place = row.place, .title = row.level > 1 ? titles.back() + " / " + list : list});
        }
        titles.push_back(row.title);
    }
    addCurves(out, text);
    return out;
}

SequenceView::SequenceView(ui::UiTree& tree, ui::UiNodeId parent, widgets::Hints& hints,
                           Language language)
    : tree_(&tree) {
    Kit kit(tree);
    const auto head = kit.add(
        parent,
        {.id = "sequence-head",
         .style = {.gap = 0, .direction = ui::UiDirection::Row, .crossAlign = ui::UiAlign::Center},
         .height = 28});
    const auto controls = kit.add(head, {.id = "sequence-controls",
                                         .style = {.gap = 4,
                                                   .minWidth = kLabel,
                                                   .maxWidth = kLabel,
                                                   .direction = ui::UiDirection::Row,
                                                   .crossAlign = ui::UiAlign::Center},
                                         .width = kLabel});
    hints.add(kit.iconButton(controls, "sequence-play", icons::kPlay),
              say(language, "Play the sequence in the scene", "在场景中播放"));
    kit.number(controls, "sequence-time", "0.00 s", theme::kPrimary);
    ruler_ = kit.add(head, {.kind = ui::UiKind::Button,
                            .id = "sequence-ruler",
                            .style = {.grow = 1},
                            .width = 1,
                            .height = 28,
                            .paint = {.fill = theme::kHeader, .hover = theme::kHeader},
                            .area = true});
    rows_ = kit.add(parent, {.kind = ui::UiKind::Scroll,
                             .id = "sequence-rows",
                             .style = {.grow = 1},
                             .paint = {.thumb = theme::kThumb}});
}

void SequenceView::show(SequenceLanes lanes, std::string_view selected) {
    const auto same = [](const SequenceLane& a, const SequenceLane& b) {
        return a.place == b.place && a.title == b.title &&
               std::ranges::equal(a.keys, b.keys, {}, &SequenceKey::place, &SequenceKey::place);
    };
    const bool kept = content_.isValid() && std::ranges::equal(lanes.lanes, shown_.lanes, same);
    shown_ = std::move(lanes);
    selected_ = selected;
    stale_ = true;
    if (!kept) {
        build();
    }
}

void SequenceView::build() {
    Kit kit(*tree_);
    if (content_.isValid()) {
        tree_->remove(content_);
    }
    content_ = kit.add(rows_, {.id = "sequence-content"});
    for (const SequenceLane& lane : shown_.lanes) {
        const auto row = kit.add(content_, {.id = "sequence-lane" + lane.place,
                                            .style = {.direction = ui::UiDirection::Row}});
        const auto label = kit.add(row, {.kind = ui::UiKind::Button,
                                         .id = "sequence-label" + lane.place,
                                         .style = {.paddingX = 8,
                                                   .minWidth = kLabel,
                                                   .maxWidth = kLabel,
                                                   .mainAlign = ui::UiAlign::Center},
                                         .width = kLabel,
                                         .paint = {.fill = 0U}});
        kit.add(label, {.kind = ui::UiKind::Text,
                        .id = "sequence-title" + lane.place,
                        .text = lane.title,
                        .textStyle = {theme::kText, theme::kFont},
                        .maxLines = 1});
        const auto track = kit.add(row, {.kind = ui::UiKind::Button,
                                         .id = std::string(kTrackId) + lane.place,
                                         .style = {.grow = 1},
                                         .width = 1,
                                         .paint = {.fill = theme::kField, .hover = theme::kField},
                                         .area = true});
        // Below the keys, which the pointer reaches there too.
        kit.add(track, {.id = std::string(kNowId) + lane.place,
                        .style = placed({}),
                        .paint = {.fill = theme::kAccent}});
        for (const SequenceKey& key : lane.keys) {
            kit.add(track, {.kind = ui::UiKind::Text,
                            .id = "sequence-name" + key.place,
                            .text = key.title,
                            .textStyle = {theme::kSecondary, theme::kNumberFont},
                            .maxLines = 1});
            kit.add(track, {.kind = ui::UiKind::Button,
                            .id = std::string(kKeyId) + key.place,
                            .drag = ui::UiDrag::Horizontal});
        }
    }
}

float SequenceView::at(double time, float width) const {
    const double part = shown_.duration > 0.0 ? time / shown_.duration : 0.0;
    return static_cast<float>(std::clamp(part, 0.0, 1.0)) * width;
}

bool SequenceView::isChosen(const SequenceLane& lane) const {
    return selected_ == lane.place || selected_.starts_with(lane.place + "/");
}

float SequenceView::heightOf(const SequenceLane& lane) const {
    return isChosen(lane) && !lane.curves.empty() ? kOpenLane : kLane;
}

void SequenceView::showTicks(float width) {
    Kit kit(*tree_);
    constexpr float kLeast = 64.0F; // Between two of them.
    const double step = shown_.duration > 0.0
                            ? roundUp(shown_.duration * static_cast<double>(kLeast / width))
                            : 1.0;
    const auto needed = static_cast<std::size_t>(std::max(shown_.duration, 0.0) / step) + 1;
    for (std::size_t i = 0; i < std::max(needed, ticks_); ++i) {
        const std::string id = std::format("sequence-tick-{}", i);
        if (i >= ticks_) {
            kit.add(ruler_, {.id = id + "-line", .paint = {.fill = theme::kEdge}});
            kit.number(ruler_, id, "", theme::kSecondary);
        }
        const float x = at(static_cast<double>(i) * step, width);
        const bool room = i < needed && x + 24.0F < width;
        tree_->setShown(tree_->find(id), room);
        tree_->setShown(tree_->find(id + "-line"), i < needed);
        tree_->setText(tree_->find(id), std::format("{:g}", static_cast<double>(i) * step));
        tree_->setStyle(tree_->find(id), placed({x + 4.0F, 7.0F, 40.0F, 14.0F}));
        tree_->setStyle(tree_->find(id + "-line"), placed({x, 6.0F, 1.0F, 22.0F}));
    }
    ticks_ = std::max(needed, ticks_);
}

void SequenceView::showTime(float width) {
    for (const SequenceLane& lane : shown_.lanes) {
        tree_->setStyle(tree_->find(std::string(kNowId) + lane.place),
                        placed({at(time_, width), 0.0F, 1.0F, heightOf(lane)}));
    }
    tree_->setText(tree_->find("sequence-time"),
                   std::format("{:.2f} / {:.2f} s", time_, shown_.duration));
    tree_->setIcon(tree_->find("sequence-play"), running_ ? icons::kPause : icons::kPlay);
}

void SequenceView::place(float width) {
    for (const SequenceLane& lane : shown_.lanes) {
        const float height = heightOf(lane);
        const auto track = tree_->find(std::string(kTrackId) + lane.place);
        tree_->setStyle(track, {.grow = 1, .minHeight = height});
        tree_->setPlots(track, lane.curves);
        tree_->setPaint(tree_->find("sequence-label" + lane.place),
                        {.fill = isChosen(lane) ? theme::kSelected : theme::kPanel});
        for (std::size_t i = 0; i < lane.keys.size(); ++i) {
            const SequenceKey& key = lane.keys[i];
            const float x = at(key.time, width);
            const float middle = height / 2.0F;
            const auto node = tree_->find(std::string(kKeyId) + key.place);
            tree_->setStyle(node, placed({std::clamp(x - (kKey / 2.0F), 0.0F, width - kKey),
                                          middle - (kKey / 2.0F), kKey, kKey}));
            const bool current = selected_ == key.place;
            tree_->setPaint(node, {.fill = current ? theme::kAccent : theme::kThumb,
                                   .border = current ? theme::kSelectedText : theme::kSecondary,
                                   .radius = 3.0F,
                                   .borderWidth = 1.0F});
            const float end = i + 1 < lane.keys.size() ? at(lane.keys[i + 1].time, width) : width;
            const float room = end - x - kKey - 4.0F;
            const auto name = tree_->find("sequence-name" + key.place);
            tree_->setShown(name, room > 20.0F && !key.title.empty());
            tree_->setStyle(name, placed({x + kKey, middle - 8.0F, std::max(room, 1.0F), 16.0F}));
        }
    }
}

void SequenceView::setTime(double seconds, bool running) {
    if (time_ != seconds || running_ != running) {
        time_ = seconds;
        running_ = running;
        stale_ = true;
    }
}

bool SequenceView::update() {
    const auto rect = tree_->rect(ruler_);
    if (!rect) {
        return false;
    }
    const float width = rect->width / tree_->scale();
    if (width < kKey || (!stale_ && width == width_)) {
        return false;
    }
    stale_ = false;
    width_ = width;
    showTicks(width);
    place(width);
    showTime(width);
    return true;
}

std::optional<SequenceView::Event> SequenceView::handleKey(const ui::UiEvent& event) {
    const std::string place = event.id.substr(kKeyId.size());
    if (event.kind == UiEventKind::Activate || event.kind == UiEventKind::DragEnd) {
        dragging_.clear();
        return Event{.kind = Event::Kind::Select, .place = place};
    }
    const auto* moved = std::get_if<float>(&event.value);
    const auto lane = std::ranges::find_if(shown_.lanes, [&](const SequenceLane& each) {
        return json_place::parentOf(place) == each.place;
    });
    if (event.kind != UiEventKind::Drag || moved == nullptr || lane == shown_.lanes.end() ||
        width_ <= 0.0F) {
        return std::nullopt;
    }
    const auto key = std::ranges::find(lane->keys, place, &SequenceKey::place);
    if (std::exchange(dragging_, place) != place) {
        dragged_ = key->time;
    }
    dragged_ += static_cast<double>(*moved / width_) * shown_.duration;
    constexpr double kFrame = 0.01; // Keys stand on whole hundredths, one at least apart.
    const double least = key == lane->keys.begin() ? 0.0 : (key - 1)->time + kFrame;
    const double most = key + 1 == lane->keys.end() ? shown_.duration : (key + 1)->time - kFrame;
    const double rounded = std::round(dragged_ / kFrame) * kFrame;
    return Event{.kind = Event::Kind::Move,
                 .place = place,
                 .time = std::clamp(rounded, least, std::max(least, most))};
}

std::optional<SequenceView::Event> SequenceView::handle(const ui::UiEvent& event) {
    if (event.id == "sequence-play" && event.kind == UiEventKind::Activate) {
        const bool over = !running_ && time_ + 0.01 >= shown_.duration;
        return Event{.kind = Event::Kind::Play, .time = over ? 0.0 : time_};
    }
    if (event.id.starts_with(kKeyId)) {
        return handleKey(event);
    }
    const auto* point = std::get_if<ui::UiPoint>(&event.value);
    const bool track = event.id.starts_with(kTrackId);
    if ((track || event.id == "sequence-ruler") && event.kind == UiEventKind::Point &&
        point != nullptr) {
        time_ = static_cast<double>(std::clamp(point->x, 0.0F, 1.0F)) * shown_.duration;
        stale_ = true;
        return Event{.kind = Event::Kind::Scrub, .time = time_};
    }
    constexpr std::string_view kLabelId = "sequence-label";
    if (event.id.starts_with(kLabelId) && event.kind == UiEventKind::Activate) {
        return Event{.kind = Event::Kind::Select, .place = event.id.substr(kLabelId.size())};
    }
    return std::nullopt;
}

} // namespace kagami::editor
