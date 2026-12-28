// SPDX-License-Identifier: Apache-2.0
#include "commands.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <format>
#include <ranges>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiNodeId;

namespace {

constexpr float kPaletteWidth = 480.0F;
constexpr float kPaletteTop = 56.0F;
constexpr std::size_t kPaletteRows = 12;
constexpr std::size_t kPaletteMost = 100; ///< Rows in the list, in view or not.

/// ASCII only; other scripts of the interface have no case.
std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return out;
}

} // namespace

std::string keyText(platform::KeyCode key, ui::UiModifiers held) {
    using platform::KeyCode;
    const auto from = [key](KeyCode first) {
        return std::to_underlying(key) - std::to_underlying(first);
    };
    std::string name;
    if (key >= KeyCode::A && key <= KeyCode::Z) {
        name = static_cast<char>('A' + from(KeyCode::A));
    } else if (key >= KeyCode::Digit0 && key <= KeyCode::Digit9) {
        name = static_cast<char>('0' + from(KeyCode::Digit0));
    } else if (key == KeyCode::Delete) {
        name = "Del";
    } else {
        KAGAMI_ASSERT(key >= KeyCode::F1 && key <= KeyCode::F12, "a shortcut has a key to name");
        name = std::format("F{}", from(KeyCode::F1) + 1);
    }
    return std::format("{}{}{}{}", held.control ? "Ctrl+" : "", held.alt ? "Alt+" : "",
                       held.shift ? "Shift+" : "", name);
}

ToolBar::ToolBar(ui::UiTree& tree, UiNodeId parent, std::string id, Hints& hints,
                 const std::vector<MenuItem>& items)
    : tree_(&tree), prefix_(id + "-") {
    Kit kit(tree);
    const auto bar = kit.add(
        parent,
        {.id = std::move(id),
         .style = {.gap = 2, .direction = UiDirection::Row, .crossAlign = UiAlign::Center}});
    for (const MenuItem& item : items) {
        if (item.separated) {
            const auto room = kit.add(bar, {.id = prefix_ + item.id + "-separator",
                                            .style = {.paddingX = 4},
                                            .width = 9,
                                            .height = ui::kUiIconGrid});
            kit.add(room, {.id = prefix_ + item.id + "-line",
                           .height = ui::kUiIconGrid,
                           .paint = {.fill = theme::kEdge}});
        }
        hints.add(kit.iconButton(bar, prefix_ + item.id, item.icon), item.title, item.key);
    }
}

UiNodeId ToolBar::find(std::string_view item) const {
    return tree_->find(std::format("{}{}", prefix_, item));
}

void ToolBar::setChecked(std::string_view item, bool checked) {
    Kit(*tree_).setRowFill(find(item), checked ? theme::kSelected : 0U);
    tree_->setTextColor(tree_->find(std::format("{}{}-icon", prefix_, item)),
                        checked ? theme::kAccent : theme::kText);
}

void ToolBar::setEnabled(std::string_view item, bool enabled) {
    tree_->setEnabled(find(item), enabled);
}

std::optional<std::string> ToolBar::handle(const ui::UiEvent& event) const {
    if (event.kind != ui::UiEventKind::Activate || !event.id.starts_with(prefix_)) {
        return std::nullopt;
    }
    return event.id.substr(prefix_.size());
}

Palette::Palette(ui::UiTree& tree, std::string id, const std::vector<MenuItem>& items,
                 std::string placeholder, std::string nothing)
    : tree_(&tree), id_(std::move(id)) {
    Kit kit(tree);
    anchor_ = kit.add(tree.root(), {.id = id_ + "-place", .shown = false});
    popup_ = kit.floating(id_, {.style = {.padding = 6, .gap = 6}});
    const auto frame =
        kit.add(popup_, {.id = id_ + "-frame",
                         .style = {.paddingX = 6,
                                   .gap = 4,
                                   .direction = UiDirection::Row,
                                   .crossAlign = UiAlign::Center},
                         .height = theme::kMenuRow,
                         .paint = {.fill = theme::kField, .radius = theme::kRadius}});
    kit.icon(frame, id_ + "-search", icons::kSearch);
    input_ = kit.add(frame, {.kind = ui::UiKind::TextField,
                             .id = id_ + "-input",
                             .style = {.padding = 3, .paddingX = 2, .grow = 1},
                             .width = 1,
                             .height = theme::kRow,
                             .textStyle = {theme::kPrimary, theme::kFont},
                             .paint = {.fill = 0U, .accent = theme::kAccent, .borderWidth = 0.0F},
                             .placeholder = std::move(placeholder),
                             .keys = true});
    list_ = kit.add(
        popup_,
        {.kind = ui::UiKind::Scroll, .id = id_ + "-list", .paint = {.thumb = theme::kThumb}});
    nothing_ = kit.text(popup_, id_ + "-nothing", std::move(nothing), theme::kSecondary);
    setItems(items);
}

void Palette::setItems(const std::vector<MenuItem>& items) {
    selected_.reset();
    for (const Item& item : items_) {
        tree_->remove(item.node);
    }
    items_.clear();
    items_.reserve(items.size());
    for (const MenuItem& item : items) {
        items_.push_back({.item = item, .words = lower(item.title + " " + item.also), .node = {}});
    }
}

UiNodeId Palette::addRow(const Item& item) {
    Kit kit(*tree_);
    const std::string row = std::format("{}-{}", id_, item.item.id);
    const auto node = kit.row(list_, row, theme::kMenuRow);
    kit.icon(node, row + "-icon", item.checked ? icons::kCheck : item.item.icon, theme::kAccent);
    kit.text(node, row + "-title", item.item.title);
    kit.spacer(node, row + "-space");
    if (!item.item.key.empty()) {
        kit.text(node, row + "-key", item.item.key, theme::kSecondary);
    }
    tree_->setEnabled(node, item.enabled);
    return node;
}

Palette::Item& Palette::known(std::string_view item) {
    const auto found =
        std::ranges::find(items_, item, [](const Item& i) { return std::string_view(i.item.id); });
    KAGAMI_ASSERT(found != items_.end(), "no such command in the palette");
    return *found;
}

void Palette::open(float width) {
    // A menu is as wide as its anchor, if that is wider.
    const float wide = std::min(kPaletteWidth, width);
    tree_->setStyle(anchor_, {.absolute = ui::UiRect{(width - wide) / 2.0F, kPaletteTop, wide, 1}});
    tree_->setShown(anchor_, true);
    if (!tree_->openPopup(popup_, {.anchor = anchor_, .gap = 0})) {
        return;
    }
    tree_->setText(input_, "");
    tree_->focus(input_);
    find("");
}

void Palette::setChecked(std::string_view item, bool checked) {
    Item& row = known(item);
    row.checked = checked;
    tree_->setIcon(tree_->find(std::format("{}-{}-icon", id_, item)),
                   checked ? icons::kCheck : row.item.icon);
}

void Palette::setEnabled(std::string_view item, bool enabled) {
    Item& row = known(item);
    row.enabled = enabled;
    tree_->setEnabled(row.node, enabled);
}

void Palette::find(std::string_view text) {
    select(std::nullopt);
    const std::string wanted = lower(text);
    std::vector<UiNodeId> rows;
    for (Item& item : items_) {
        item.found = rows.size() < kPaletteMost &&
                     std::ranges::all_of(
                         wanted | std::views::split(' '),
                         [&](const auto& word) {
                             return item.words.contains(std::string_view(word.begin(), word.end()));
                         });
        if (!item.found) {
            tree_->remove(std::exchange(item.node, {}));
            continue;
        }
        if (!item.node.isValid()) {
            item.node = addRow(item);
        }
        rows.push_back(item.node);
    }
    tree_->setOrder(list_, rows);
    const float height = theme::kMenuRow * static_cast<float>(std::min(rows.size(), kPaletteRows));
    tree_->setStyle(list_, {.minHeight = height, .maxHeight = height});
    tree_->setShown(nothing_, rows.empty());
    step(1);
}

void Palette::select(std::optional<std::size_t> item) {
    Kit kit(*tree_);
    if (selected_) {
        kit.setRowFill(items_[*selected_].node, 0U);
    }
    selected_ = item;
    if (!item) {
        tree_->setScroll(list_, 0.0F);
        return;
    }
    kit.setRowFill(items_[*item].node, theme::kSelected);
    // With as many rows above it as below, where the list has them.
    const auto above = std::ranges::count_if(items_ | std::views::take(*item), &Item::found);
    constexpr float kMiddle = static_cast<float>(kPaletteRows) / 2.0F;
    tree_->setScroll(list_,
                     theme::kMenuRow * std::max(0.0F, static_cast<float>(above) + 1.0F - kMiddle));
}

void Palette::step(int by) {
    const std::size_t count = items_.size();
    const std::size_t next = by > 0 ? 1 : count - 1;
    std::size_t at = selected_.value_or(by > 0 ? count - 1 : 0);
    for (std::size_t i = 0; i < count; ++i) {
        at = (at + next) % count;
        if (items_[at].found && items_[at].enabled) {
            select(at);
            return;
        }
    }
}

std::optional<std::string> Palette::choose(const Item& item) {
    tree_->closePopup(popup_);
    return item.item.id;
}

std::optional<std::string> Palette::handle(const ui::UiEvent& event) {
    if (event.id == id_ && event.kind == ui::UiEventKind::Closed) {
        tree_->setShown(anchor_, false);
        return std::nullopt;
    }
    if (event.id == id_ + "-input") {
        if (event.kind == ui::UiEventKind::ValueChanged) {
            find(std::get<std::string>(event.value));
        } else if (event.kind == ui::UiEventKind::Key) {
            const auto key = std::get<ui::UiKey>(event.value);
            step(key == ui::UiKey::Up || key == ui::UiKey::PageUp ? -1 : 1);
        } else if (event.kind == ui::UiEventKind::Submit && selected_) {
            return choose(items_[*selected_]);
        }
        return std::nullopt;
    }
    if (event.kind != ui::UiEventKind::Activate || !event.id.starts_with(id_)) {
        return std::nullopt;
    }
    const auto item = std::ranges::find(items_, tree_->find(event.id), &Item::node);
    if (item == items_.end() || !item->node.isValid()) {
        return std::nullopt;
    }
    return choose(*item);
}

} // namespace kagami::widgets
