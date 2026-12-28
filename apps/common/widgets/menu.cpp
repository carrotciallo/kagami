// SPDX-License-Identifier: Apache-2.0
#include "menu.hpp"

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

std::vector<MenuItem> itemsOf(const std::string& id, const std::vector<std::string>& options) {
    std::vector<MenuItem> items;
    items.reserve(options.size());
    for (std::size_t i = 0; i < options.size(); ++i) {
        items.push_back({.id = std::format("{}-{}", id, i), .title = options[i]});
    }
    return items;
}

} // namespace

Menu::Menu(ui::UiTree& tree, std::string id, const std::vector<MenuItem>& items) : tree_(&tree) {
    addLevel(std::move(id), 0);
    for (const MenuItem& item : items) {
        addItem(item);
    }
}

void Menu::addLevel(std::string id, std::size_t parent) {
    const auto popup = Kit(*tree_).floating(
        std::move(id), {.kind = ui::UiKind::Scroll, .style = {.padding = 5, .minWidth = 190}});
    levels_.push_back({.popup = popup, .parent = parent});
}

void Menu::addItem(const MenuItem& item) {
    Kit kit(*tree_);
    std::size_t level = 0;
    if (!item.within.empty()) {
        const auto parent = std::ranges::find(items_, item.within, &Item::id);
        KAGAMI_ASSERT(parent != items_.end(), "a menu item is within one that does not come first");
        if (parent->opens == 0) {
            parent->opens = levels_.size();
            addLevel(item.within + "-menu", static_cast<std::size_t>(parent - items_.begin()));
            kit.icon(parent->node, item.within + "-more", icons::kClosed);
        }
        level = parent->opens;
    }
    const UiNodeId popup = levels_[level].popup;
    if (item.separated) {
        const auto room = kit.add(
            popup,
            {.id = item.id + "-separator", .style = {.padding = 4, .paddingX = 4}, .height = 9});
        kit.add(room, {.id = item.id + "-line", .height = 1, .paint = {.fill = theme::kEdge}});
    }
    const auto row = kit.row(popup, item.id, theme::kMenuRow);
    kit.icon(row, item.id + "-icon", item.icon, theme::kAccent);
    kit.text(row, item.id + "-title", item.title);
    kit.spacer(row, item.id + "-space");
    if (!item.key.empty()) {
        kit.text(row, item.id + "-key", item.key, theme::kSecondary);
    }
    items_.push_back({.id = item.id, .node = row, .level = level});
}

void Menu::openBelow(UiNodeId anchor) {
    over_.reset();
    tree_->openPopup(levels_.front().popup, {.anchor = anchor, .gap = 4});
}

void Menu::openAtPointer() {
    over_.reset();
    tree_->openPopup(levels_.front().popup, {.placement = ui::UiPlacement::Pointer});
}

void Menu::openLevel(std::size_t level) {
    const UiNodeId item = items_[levels_[level].parent].node;
    tree_->openPopup(levels_[level].popup, {.placement = ui::UiPlacement::Beside, .anchor = item});
    Kit(*tree_).setRowFill(item, theme::kRaised);
}

bool Menu::levelOpen(std::size_t level) const {
    return tree_->describe(levels_[level].popup)->shown;
}

bool Menu::isOpen() const {
    return levelOpen(0);
}

void Menu::setChecked(std::string_view item, bool checked) {
    tree_->setIcon(tree_->find(std::format("{}-icon", item)),
                   checked ? icons::kCheck : ui::UiIcon{});
}

void Menu::setEnabled(std::string_view item, bool enabled) {
    tree_->setEnabled(tree_->find(item), enabled);
}

std::optional<std::string> Menu::handle(const ui::UiEvent& event) {
    if (event.kind == ui::UiEventKind::Closed) {
        const auto level = std::ranges::find(levels_, tree_->find(event.id), &Level::popup);
        if (level != levels_.end() && level != levels_.begin()) {
            Kit(*tree_).setRowFill(items_[level->parent].node, 0U);
        }
        return std::nullopt;
    }
    if (event.kind != ui::UiEventKind::Activate && event.kind != ui::UiEventKind::Shortcut) {
        return std::nullopt;
    }
    const auto item = std::ranges::find(items_, event.id, &Item::id);
    if (item == items_.end() || !tree_->enabled(item->node)) {
        return std::nullopt;
    }
    if (item->opens != 0) {
        openLevel(item->opens);
        return std::nullopt;
    }
    tree_->closePopup(levels_.front().popup);
    return item->id;
}

void Menu::remove() {
    for (const Level& level : levels_) {
        tree_->remove(level.popup);
    }
}

std::optional<std::size_t> Menu::itemUnderPointer() const {
    UiNodeId id = tree_->hovered();
    while (id.isValid()) {
        const auto item = std::ranges::find(items_, id, &Item::node);
        if (item != items_.end()) {
            return static_cast<std::size_t>(item - items_.begin());
        }
        id = tree_->parent(id);
    }
    return std::nullopt;
}

bool Menu::update(float seconds) {
    constexpr float kDelay = 0.15F; // The pointer may cross other items on its way to the menu.
    if (!isOpen()) {
        return false;
    }
    const auto item = itemUnderPointer();
    if (item != over_) {
        over_ = item;
        rested_ = 0.0F;
        settled_ = false;
    }
    rested_ += seconds;
    if (!item || settled_ || rested_ < kDelay) {
        return false;
    }
    settled_ = true;
    bool changed = false;
    for (std::size_t i = 1; i < levels_.size(); ++i) {
        const bool sibling =
            items_[levels_[i].parent].level == items_[*item].level && items_[*item].opens != i;
        if (sibling && levelOpen(i)) {
            tree_->closePopup(levels_[i].popup);
            changed = true;
        }
    }
    const std::size_t opens = items_[*item].opens;
    if (opens != 0 && !levelOpen(opens) && tree_->enabled(items_[*item].node)) {
        openLevel(opens);
        changed = true;
    }
    return changed;
}

Select::Select(ui::UiTree& tree, UiNodeId parent, std::string id,
               const std::vector<std::string>& options, std::size_t selected)
    : tree_(&tree), id_(std::move(id)), options_(options),
      menu_(tree, id_ + "-options", itemsOf(id_, options)) {
    Kit kit(tree);
    const auto button = kit.add(parent, {.kind = ui::UiKind::Button,
                                         .id = id_,
                                         .style = {.paddingX = 6,
                                                   .gap = 6,
                                                   .direction = UiDirection::Row,
                                                   .crossAlign = UiAlign::Center},
                                         .height = theme::kRow,
                                         .paint = {.fill = theme::kField,
                                                   .accent = theme::kAccent,
                                                   .radius = theme::kRadius,
                                                   .hover = theme::kRaised},
                                         .transition = theme::kFade});
    kit.add(button, {.kind = ui::UiKind::Text,
                     .id = id_ + "-value",
                     .style = {.grow = 1},
                     .width = 1,
                     .textStyle = {theme::kPrimary, theme::kFont},
                     .maxLines = 1});
    kit.icon(button, id_ + "-open", icons::kOpen);
    set(selected);
}

std::string Select::option(std::size_t index) const {
    return std::format("{}-{}", id_, index);
}

void Select::set(std::size_t selected, bool mixed) {
    selected_ = selected;
    mixed_ = mixed;
    tree_->setText(tree_->find(id_ + "-value"), mixed ? std::string(kMixed) : options_[selected]);
    for (std::size_t i = 0; i < options_.size(); ++i) {
        menu_.setChecked(option(i), i == selected && !mixed);
    }
}

bool Select::handle(const ui::UiEvent& event) {
    if (event.id == id_ && event.kind == ui::UiEventKind::Activate) {
        menu_.openBelow(tree_->find(id_));
        tree_->focus(tree_->find(option(selected_))); // For the arrow keys.
        return false;
    }
    const auto chosen = menu_.handle(event);
    if (!chosen) {
        return false;
    }
    std::size_t index = 0;
    while (option(index) != *chosen) {
        ++index;
    }
    const bool changed = index != selected_ || mixed_;
    set(index);
    return changed;
}

void Select::remove() {
    menu_.remove();
    tree_->remove(tree_->find(id_));
}

} // namespace kagami::widgets
