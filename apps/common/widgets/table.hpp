// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace kagami::widgets {

/// Rows in columns, or a tree with one column and no header. Only the rows in view have nodes, and
/// they stay with their key, so many thousand rows cost no more than a full window of them.
class Table {
public:
    using Key = std::uint64_t; ///< Of a row, for as long as it means the same thing.
    struct Column {
        std::string title;
        float width = 0.0F; ///< Logical pixels; 0 takes the room that is left.
        bool number = false;
        bool sortable = false;
    };
    struct Row {
        Key key = 0;
        std::vector<std::string> cells; ///< One for each column.
        render_2d::UiIcon icon;
        std::uint8_t level = 0; ///< Rows below with a higher level are within this one.
    };
    struct Desc {
        std::string id;
        std::vector<Column> columns;
        bool header = true;
        bool tree = false;     ///< Leaves room for the levels and folds them.
        bool multiple = false; ///< Control and Shift select several rows.
        std::string carries;   ///< What rows are when they are dragged onto each other; or empty.
    };
    enum class Change : std::uint8_t {
        Selection,
        Open, ///< A double click or Enter on `row`.
        Menu, ///< A right click; it may have changed the selection too.
        Sort, ///< The rows should come in the order of sort().
        Move  ///< `row` was dropped onto `onto`, or beside all rows.
    };
    struct Event {
        Change change = Change::Selection;
        std::optional<Key> row;
        std::optional<Key> onto;
    };
    struct Sort {
        std::size_t column = 0;
        bool descending = false;
    };

    /// Fills `parent`, which is a column with a height of its own.
    Table(render_2d::UiTree& tree, render_2d::UiNodeId parent, Desc desc);

    /// All rows, also the folded ones, each before those within it. Rows that are gone leave the
    /// selection.
    void setRows(std::vector<Row> rows);
    /// Selects one row, unfolds what it is within and scrolls to it.
    void select(Key key);
    /// Selects these rows, where they are; the last one is the current one. Others may be gone.
    void mark(std::span<const Key> keys);
    /// Scrolls to a row at the next update().
    void reveal(Key key) { reveal_ = key; }
    [[nodiscard]] bool has(Key key) const;
    [[nodiscard]] const std::unordered_set<Key>& selection() const { return selection_; }
    /// The row that was selected last and that the keys start from.
    [[nodiscard]] std::optional<Key> current() const { return current_; }
    [[nodiscard]] std::optional<Sort> sort() const { return sort_; }
    [[nodiscard]] std::optional<Event> handle(const render_2d::UiEvent& event);
    /// Gives the rows in view their nodes; before each UiTree::layout(). True after a change. The
    /// first one needs a layout() for the size of the table.
    bool update();

private:
    struct Mounted {
        Key key = 0;
        render_2d::UiNodeId node;
        std::size_t position = 0; ///< Among the shown rows.
    };
    void addHeader(render_2d::UiNodeId parent);
    void showSort();
    void resize(std::size_t column, float by);
    [[nodiscard]] render_2d::UiStyle cellStyle(std::size_t column) const;
    [[nodiscard]] std::string rowId(Key key) const;
    render_2d::UiNodeId mount(const Row& row);
    void fill(const Mounted& mounted);
    /// Finds the rows that are not folded.
    void unfold();
    void fold(Key key, bool closed);
    [[nodiscard]] bool hasRowsWithin(std::size_t index) const;
    [[nodiscard]] std::optional<std::size_t> positionOf(std::optional<Key> key) const;
    [[nodiscard]] const Row& at(std::size_t position) const { return rows_[shown_[position]]; }
    [[nodiscard]] std::optional<Key> keyOf(std::string_view node) const;
    /// As a click with these modifiers does.
    [[nodiscard]] bool pick(std::size_t position, render_2d::UiModifiers held);
    [[nodiscard]] bool key(render_2d::UiKey key);
    [[nodiscard]] std::optional<Event> selected(bool changed) const;
    [[nodiscard]] std::optional<Event> handleList(const render_2d::UiEvent& event);
    [[nodiscard]] std::optional<Event> handleRow(const render_2d::UiEvent& event, Key row,
                                                 std::size_t position);

    render_2d::UiTree* tree_;
    Desc desc_;
    render_2d::UiNodeId list_;
    std::vector<Row> rows_;
    std::vector<std::size_t> shown_; ///< Indices in rows_ of those that are not folded.
    std::unordered_set<Key> closed_;
    std::unordered_set<Key> selection_;
    std::optional<Key> current_;
    std::optional<Key> anchor_; ///< Where a selection with Shift starts.
    std::optional<Key> reveal_; ///< To scroll to at the next update().
    std::optional<Sort> sort_;
    std::vector<Mounted> mounted_;
    bool focused_ = false;
    bool stale_ = true; ///< The nodes show old contents.
};

} // namespace kagami::widgets
