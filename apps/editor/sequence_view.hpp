// SPDX-License-Identifier: Apache-2.0
#pragma once

// A sequence on a time line (RFC 0006 §4 ED6): one lane for each list of keys, with the curves of
// its values. The owner makes the changes.

#include "document_view.hpp"
#include "floating.hpp"
#include "labels.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

struct SequenceKey {
    std::string place; ///< In the document.
    std::string title;
    double time = 0.0;
};
struct SequenceLane {
    std::string place; ///< Of the list.
    std::string title;
    std::vector<SequenceKey> keys;
    std::vector<render_2d::UiPlot> curves; ///< Over the whole duration, each in its own range.
};
struct SequenceLanes {
    double duration = 0.0;
    std::vector<SequenceLane> lanes;
};
/// Of the text of a `*.sequence.json` and its rows. Without curves while the text has a problem.
[[nodiscard]] SequenceLanes lanesOf(std::span<const DocumentRow> rows, const std::string& text);

class SequenceView {
public:
    /// Fills `parent`, which is a column with a height of its own.
    SequenceView(render_2d::UiTree& tree, render_2d::UiNodeId parent, widgets::Hints& hints,
                 Language language);

    /// `selected` is a place in the document.
    void show(SequenceLanes lanes, std::string_view selected);
    /// Where the sequence plays or stands.
    void setTime(double seconds, bool running);
    [[nodiscard]] double time() const { return time_; }

    struct Event {
        enum class Kind : std::uint8_t {
            Select, ///< `place`.
            Move,   ///< The key at `place` to `time`; the steps of a drag.
            Scrub,  ///< To `time`.
            Play    ///< From `time`, or no further.
        } kind = Kind::Select;
        std::string place;
        double time = 0.0;
    };
    [[nodiscard]] std::optional<Event> handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(). True after a change.
    bool update();

private:
    void build();
    void place(float width);
    void showTicks(float width);
    void showTime(float width);
    [[nodiscard]] std::optional<Event> handleKey(const render_2d::UiEvent& event);
    [[nodiscard]] bool isChosen(const SequenceLane& lane) const;
    [[nodiscard]] float heightOf(const SequenceLane& lane) const;
    [[nodiscard]] float at(double time, float width) const;

    render_2d::UiTree* tree_;
    SequenceLanes shown_;
    std::string selected_;
    render_2d::UiNodeId ruler_;
    render_2d::UiNodeId rows_;    ///< Of the lanes.
    render_2d::UiNodeId content_; ///< The lanes, in rows_; made anew by build().
    double time_ = 0.0;
    double dragged_ = 0.0; ///< Where the pointer has the key, which stays between its neighbors.
    std::string dragging_;
    float width_ = 0.0F; ///< Of the tracks in logical pixels, at the last update().
    std::size_t ticks_ = 0;
    bool running_ = false;
    bool stale_ = true;
};

} // namespace kagami::editor
