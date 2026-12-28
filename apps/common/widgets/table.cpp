// SPDX-License-Identifier: Apache-2.0
#include "table.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <format>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiNodeId;

namespace {

constexpr float kGap = 8.0F;
constexpr float kIndent = 14.0F;
constexpr float kLeastWidth = 32.0F; ///< Of a column that the user makes smaller.

ui::UiStyle rowStyle() {
    return {.paddingX = kGap + 2.0F, // The scroll bar stays clear of the last column.
            .gap = kGap,
            .direction = UiDirection::Row,
            .crossAlign = UiAlign::Center};
}

} // namespace

Table::Table(ui::UiTree& tree, UiNodeId parent, Desc desc) : tree_(&tree), desc_(std::move(desc)) {
    if (desc_.header) {
        addHeader(parent);
    }
    list_ = Kit(tree).add(parent, {.kind = ui::UiKind::List,
                                   .id = desc_.id,
                                   .style = {.grow = 1},
                                   // The current row shows the focus.
                                   .paint = {.accent = 0U, .thumb = theme::kThumb},
                                   .rowHeight = theme::kRow,
                                   .accepts = desc_.carries,
                                   .keys = true,
                                   .contextMenu = true});
}

void Table::addHeader(UiNodeId parent) {
    Kit kit(*tree_);
    const auto header = kit.add(parent, {.id = desc_.id + "-header",
                                         .style = rowStyle(),
                                         .height = theme::kRow,
                                         .paint = {.fill = theme::kSection}});
    for (std::size_t i = 0; i < desc_.columns.size(); ++i) {
        const Column& column = desc_.columns[i];
        const std::string id = std::format("{}-column-{}", desc_.id, i);
        // The handle reaches over the gap and moves the border between two columns.
        const auto cell = kit.add(
            header, {.id = id + "-cell", .style = cellStyle(i), .width = 1, .height = theme::kRow});
        const auto title =
            kit.add(cell, {.kind = column.sortable ? ui::UiKind::Button : ui::UiKind::Box,
                           .id = id,
                           .style = {.gap = 4,
                                     .direction = UiDirection::Row,
                                     .mainAlign = column.number ? UiAlign::End : UiAlign::Start,
                                     .crossAlign = UiAlign::Center},
                           .height = theme::kRow,
                           .paint = {.fill = 0U,
                                     .accent = theme::kAccent,
                                     .radius = 0.0F,
                                     .hover = theme::kRaised},
                           .transition = theme::kFade});
        kit.text(title, id + "-title", column.title, theme::kSecondary);
        kit.icon(title, id + "-sort", {});
        tree_->setShown(tree_->find(id + "-sort"), false);
        if (i > 0) {
            const auto handle =
                kit.add(cell, {.kind = ui::UiKind::Button,
                               .id = id + "-border",
                               .style = {.mainAlign = UiAlign::Center,
                                         .crossAlign = UiAlign::Center,
                                         .absolute = {{-kGap, 0, kGap, theme::kRow}}},
                               .paint = {.fill = 0U, .accent = theme::kAccent},
                               .drag = ui::UiDrag::Horizontal});
            kit.add(
                handle,
                {.id = id + "-line", .width = 1, .height = 12, .paint = {.fill = theme::kThumb}});
        }
    }
}

ui::UiStyle Table::cellStyle(std::size_t column) const {
    const float width = desc_.columns[column].width;
    return width > 0.0F ? ui::UiStyle{.minWidth = width, .maxWidth = width}
                        : ui::UiStyle{.grow = 1};
}

std::string Table::rowId(Key key) const {
    return std::format("{}-{}", desc_.id, key);
}

UiNodeId Table::mount(const Row& row) {
    Kit kit(*tree_);
    const std::string id = rowId(row.key);
    const auto node = kit.add(list_, {.kind = ui::UiKind::Button,
                                      .id = id,
                                      .style = rowStyle(),
                                      .transition = theme::kFade,
                                      .carries = desc_.carries,
                                      .accepts = desc_.carries,
                                      .contextMenu = true});
    for (std::size_t i = 0; i < desc_.columns.size(); ++i) {
        const std::string cell = std::format("{}-cell-{}", id, i);
        UiNodeId parent = node;
        if (i == 0) {
            ui::UiStyle style = cellStyle(i);
            style.gap = 4;
            style.direction = UiDirection::Row;
            style.crossAlign = UiAlign::Center;
            parent = kit.add(node, {.id = id + "-first", .style = style, .width = 1});
            if (desc_.tree) {
                kit.add(parent, {.id = id + "-indent", .height = 1});
                kit.add(parent, {.kind = ui::UiKind::Button,
                                 .id = id + "-fold",
                                 .width = ui::kUiIconGrid,
                                 .height = theme::kRow,
                                 .textStyle = {theme::kSecondary},
                                 .paint = {.fill = 0U, .hover = 0U}});
            }
            kit.icon(parent, id + "-icon", {});
        }
        const bool number = desc_.columns[i].number;
        kit.add(parent, {.kind = ui::UiKind::Text,
                         .id = cell,
                         .style = i == 0 ? ui::UiStyle{.grow = 1} : cellStyle(i),
                         .width = 1,
                         .textStyle = {theme::kText, number ? theme::kNumberFont : theme::kFont},
                         .font = number ? tree_->numberFont() : std::nullopt,
                         .maxLines = 1,
                         .textAlign = number ? ui::TextAlign::End : ui::TextAlign::Start});
    }
    return node;
}

void Table::fill(const Mounted& mounted) {
    const std::size_t index = shown_[mounted.position];
    const Row& row = rows_[index];
    const std::string id = rowId(row.key);
    const bool selected = selection_.contains(row.key);
    tree_->setPaint(mounted.node, {.fill = selected ? theme::kSelected : 0U,
                                   .border = focused_ && row.key == current_ ? theme::kAccent : 0U,
                                   .accent = theme::kAccent,
                                   .radius = 0.0F,
                                   .borderWidth = 1.0F,
                                   .hover = selected ? theme::kSelected : theme::kRaised});
    const auto icon = tree_->find(id + "-icon");
    tree_->setShown(icon, !row.icon.empty());
    tree_->setIcon(icon, row.icon);
    tree_->setTextColor(icon, selected ? theme::kAccent : theme::kSecondary);
    if (desc_.tree) {
        const float indent = kIndent * static_cast<float>(row.level);
        tree_->setStyle(tree_->find(id + "-indent"), {.minWidth = indent, .maxWidth = indent});
        const auto fold = tree_->find(id + "-fold");
        ui::UiIcon chevron;
        if (hasRowsWithin(index)) {
            chevron = closed_.contains(row.key) ? icons::kClosed : icons::kOpen;
        }
        tree_->setIcon(fold, chevron);
    }
    for (std::size_t i = 0; i < desc_.columns.size(); ++i) {
        const auto cell = tree_->find(std::format("{}-cell-{}", id, i));
        tree_->setText(cell, row.cells[i]);
        const std::uint32_t color = i == 0 ? theme::kText : theme::kSecondary;
        tree_->setTextColor(cell, selected ? theme::kSelectedText : color);
        if (i > 0) {
            tree_->setStyle(cell, cellStyle(i));
        }
    }
}

bool Table::update() {
    tree_->setRowCount(list_, shown_.size());
    if (reveal_ && tree_->rect(list_)) { // Else it has no size to scroll in yet.
        if (const auto position = positionOf(std::exchange(reveal_, {}))) {
            tree_->revealRow(list_, *position);
        }
    }
    const ui::UiRows view = tree_->rowsInView(list_);
    // A row that is dragged has to stay until the pointer lets it go.
    const auto held = std::ranges::find_if(
        mounted_, [&](const Mounted& mounted) { return mounted.node == tree_->captured(); });
    const std::optional<Key> heldKey =
        held == mounted_.end() ? std::nullopt : std::optional(held->key);
    std::vector<std::size_t> wanted;
    const auto heldAt = positionOf(heldKey);
    if (heldAt && (*heldAt < view.begin || *heldAt >= view.end)) {
        wanted.push_back(*heldAt);
    }
    for (std::size_t i = view.begin; i < view.end; ++i) {
        wanted.push_back(i);
    }
    const bool same = std::ranges::equal(wanted, mounted_, {}, {}, &Mounted::position);
    if (same && !stale_) {
        return false;
    }
    std::vector<Mounted> next;
    std::vector<ui::UiListRow> places;
    for (const std::size_t position : wanted) {
        const Key key = at(position).key;
        const auto old = std::ranges::find(mounted_, key, &Mounted::key);
        Mounted row{.key = key, .position = position};
        const bool kept = old != mounted_.end();
        if (kept) {
            row.node = old->node;
            mounted_.erase(old);
        } else {
            row.node = mount(at(position));
        }
        if (stale_ || !kept) {
            fill(row);
        }
        next.push_back(row);
        places.push_back({.node = row.node, .row = position});
    }
    for (const Mounted& gone : mounted_) {
        tree_->remove(gone.node);
    }
    mounted_ = std::move(next);
    stale_ = false;
    const bool placed = tree_->setRows(list_, places);
    KAGAMI_ASSERT(placed, "a table lost track of its rows");
    return true;
}

bool Table::hasRowsWithin(std::size_t index) const {
    return index + 1 < rows_.size() && rows_[index + 1].level > rows_[index].level;
}

void Table::unfold() {
    shown_.clear();
    std::optional<std::uint8_t> closed; ///< Level of the closed row that holds the next ones.
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        if (closed && rows_[i].level > *closed) {
            continue;
        }
        closed.reset();
        if (closed_.contains(rows_[i].key)) {
            closed = rows_[i].level;
        }
        shown_.push_back(i);
    }
    stale_ = true;
}

void Table::setRows(std::vector<Row> rows) {
    rows_ = std::move(rows);
    std::unordered_set<Key> keys;
    for (const Row& row : rows_) {
        KAGAMI_ASSERT(row.cells.size() == desc_.columns.size(), "a row needs a cell per column");
        const bool added = keys.insert(row.key).second;
        KAGAMI_ASSERT(added, "two rows of a table have one key");
    }
    std::erase_if(selection_, [&](Key key) { return !keys.contains(key); });
    for (std::optional<Key>* kept : {&current_, &anchor_}) {
        if (*kept && !keys.contains(**kept)) {
            kept->reset();
        }
    }
    unfold();
}

std::optional<std::size_t> Table::positionOf(std::optional<Key> key) const {
    if (!key) {
        return std::nullopt;
    }
    const auto found =
        std::ranges::find_if(shown_, [&](std::size_t index) { return rows_[index].key == *key; });
    return found == shown_.end() ? std::nullopt
                                 : std::optional(static_cast<std::size_t>(found - shown_.begin()));
}

void Table::select(Key key) {
    const auto row = std::ranges::find(rows_, key, &Row::key);
    KAGAMI_ASSERT(row != rows_.end(), "a table cannot select a row that it does not have");
    auto level = row->level;
    for (auto above = row; above != rows_.begin();) {
        --above;
        if (above->level < level) {
            level = above->level;
            closed_.erase(above->key);
        }
    }
    unfold();
    selection_ = {key};
    current_ = anchor_ = reveal_ = key;
}

bool Table::has(Key key) const {
    return std::ranges::contains(rows_, key, &Row::key);
}

void Table::mark(std::span<const Key> keys) {
    selection_.clear();
    current_.reset();
    for (const Key key : keys) {
        if (has(key)) {
            selection_.insert(key);
            current_ = key;
        }
    }
    anchor_ = current_;
    stale_ = true;
}

void Table::fold(Key key, bool closed) {
    if (closed) {
        closed_.insert(key);
    } else {
        closed_.erase(key);
    }
    unfold();
    if (current_ && !positionOf(current_)) {
        current_ = key; // The keys go on from here.
    }
}

bool Table::pick(std::size_t position, ui::UiModifiers held) {
    const Key key = at(position).key;
    const auto before = selection_;
    const auto from = desc_.multiple && held.shift ? positionOf(anchor_) : std::nullopt;
    if (from) {
        selection_.clear();
        for (std::size_t i = std::min(*from, position); i <= std::max(*from, position); ++i) {
            selection_.insert(at(i).key);
        }
    } else if (desc_.multiple && held.control) {
        if (selection_.erase(key) == 0) {
            selection_.insert(key);
        }
        anchor_ = key;
    } else {
        selection_ = {key};
        anchor_ = key;
    }
    current_ = reveal_ = key;
    stale_ = true;
    return selection_ != before;
}

bool Table::key(ui::UiKey key) {
    if (shown_.empty()) {
        return false;
    }
    const std::size_t last = shown_.size() - 1;
    const auto position = positionOf(current_);
    if (!position) {
        return pick(key == ui::UiKey::End ? last : 0, {});
    }
    const ui::UiRows view = tree_->rowsInView(list_);
    // The view has a row more on either side.
    const std::size_t page = std::max<std::size_t>(view.end - view.begin, 4) - 3;
    std::size_t next = *position;
    switch (key) {
    case ui::UiKey::Up:
        next -= std::min<std::size_t>(next, 1);
        break;
    case ui::UiKey::Down:
        next = std::min(next + 1, last);
        break;
    case ui::UiKey::PageUp:
        next -= std::min(next, page);
        break;
    case ui::UiKey::PageDown:
        next = std::min(next + page, last);
        break;
    case ui::UiKey::Home:
        next = 0;
        break;
    case ui::UiKey::End:
        next = last;
        break;
    case ui::UiKey::Left:
    case ui::UiKey::Right: {
        const bool within = hasRowsWithin(shown_[next]);
        const bool closed = closed_.contains(at(next).key);
        if (within && closed == (key == ui::UiKey::Right)) {
            fold(at(next).key, !closed);
            return false;
        }
        if (key == ui::UiKey::Right) {
            next += within ? 1 : 0;
            break;
        }
        const auto level = at(next).level;
        while (next > 0 && level > 0 && at(next).level >= level) {
            --next;
        }
        break;
    }
    }
    return next != *position && pick(next, {.shift = tree_->modifiers().shift});
}

void Table::showSort() {
    for (std::size_t i = 0; i < desc_.columns.size(); ++i) {
        const std::string id = std::format("{}-column-{}", desc_.id, i);
        const bool on = sort_ && sort_->column == i;
        const auto icon = tree_->find(id + "-sort");
        tree_->setShown(icon, on);
        tree_->setIcon(icon, on && sort_->descending ? icons::kOpen : icons::kUp);
        tree_->setTextColor(tree_->find(id + "-title"), on ? theme::kPrimary : theme::kSecondary);
    }
}

void Table::resize(std::size_t column, float by) {
    float& left = desc_.columns[column - 1].width;
    float& right = desc_.columns[column].width;
    // One that takes the rest gives way by itself.
    by = left > 0.0F ? std::max(by, kLeastWidth - left) : by;
    by = right > 0.0F ? std::min(by, right - kLeastWidth) : by;
    left += left > 0.0F ? by : 0.0F;
    right -= right > 0.0F ? by : 0.0F;
    for (const std::size_t i : {column - 1, column}) {
        tree_->setStyle(tree_->find(std::format("{}-column-{}-cell", desc_.id, i)), cellStyle(i));
    }
    stale_ = true;
}

std::optional<Table::Key> Table::keyOf(std::string_view node) const {
    const auto id = tree_->find(node);
    const auto row = std::ranges::find(mounted_, id, &Mounted::node);
    return row == mounted_.end() ? std::nullopt : std::optional(row->key);
}

std::optional<Table::Event> Table::selected(bool changed) const {
    return changed ? std::optional(Event{.change = Change::Selection, .row = current_, .onto = {}})
                   : std::nullopt;
}

std::optional<Table::Event> Table::handleList(const ui::UiEvent& event) {
    using ui::UiEventKind;
    switch (event.kind) {
    case UiEventKind::Key:
        return selected(key(std::get<ui::UiKey>(event.value)));
    case UiEventKind::Activate:
        return current_ ? std::optional(Event{.change = Change::Open, .row = current_, .onto = {}})
                        : std::nullopt;
    case UiEventKind::FocusChanged:
        focused_ = std::get<bool>(event.value);
        stale_ = true;
        return std::nullopt;
    case UiEventKind::ContextMenu:
        return Event{.change = Change::Menu, .row = {}, .onto = {}};
    case UiEventKind::Drop:
        return Event{
            .change = Change::Move, .row = keyOf(std::get<std::string>(event.value)), .onto = {}};
    case UiEventKind::ValueChanged:
    case UiEventKind::Submit:
    case UiEventKind::Drag:
    case UiEventKind::DragEnd:
    case UiEventKind::DoubleClick:
    case UiEventKind::CarryStart:
    case UiEventKind::Closed:
    case UiEventKind::Shortcut:
    case UiEventKind::Point:
        return std::nullopt;
    }
    std::unreachable();
}

std::optional<Table::Event> Table::handleRow(const ui::UiEvent& event, Key row,
                                             std::size_t position) {
    using ui::UiEventKind;
    if (event.kind == UiEventKind::Activate) {
        return selected(pick(position, tree_->modifiers()));
    }
    if (event.kind == UiEventKind::DoubleClick) {
        return Event{.change = Change::Open, .row = row, .onto = {}};
    }
    if (event.kind == UiEventKind::ContextMenu) {
        if (!selection_.contains(row)) {
            (void)pick(position, {}); // Said by Change::Menu.
        }
        return Event{.change = Change::Menu, .row = row, .onto = {}};
    }
    if (event.kind == UiEventKind::Drop) {
        return Event{
            .change = Change::Move, .row = keyOf(std::get<std::string>(event.value)), .onto = row};
    }
    return std::nullopt;
}

std::optional<Table::Event> Table::handle(const ui::UiEvent& event) {
    using ui::UiEventKind;
    if (event.id == desc_.id) {
        return handleList(event);
    }
    if (!event.id.starts_with(desc_.id)) {
        return std::nullopt;
    }
    for (std::size_t i = 0; desc_.header && i < desc_.columns.size(); ++i) {
        const std::string id = std::format("{}-column-{}", desc_.id, i);
        if (event.kind == UiEventKind::Drag && event.id == id + "-border") {
            resize(i, std::get<float>(event.value));
            return std::nullopt;
        }
        if (event.kind == UiEventKind::Activate && event.id == id) {
            sort_ =
                Sort{.column = i, .descending = sort_ && sort_->column == i && !sort_->descending};
            showSort();
            return Event{.change = Change::Sort, .row = {}, .onto = {}};
        }
    }
    constexpr std::string_view kFold = "-fold";
    std::string_view name = event.id;
    const bool onFold = name.ends_with(kFold);
    if (onFold) {
        name.remove_suffix(kFold.size());
    }
    const auto row = keyOf(name);
    const auto position = positionOf(row);
    if (!row || !position) {
        return std::nullopt;
    }
    if (!onFold || !hasRowsWithin(shown_[*position])) {
        return handleRow(event, *row, *position);
    }
    if (event.kind == UiEventKind::Activate) {
        fold(*row, !closed_.contains(*row));
    }
    return std::nullopt;
}

} // namespace kagami::widgets
