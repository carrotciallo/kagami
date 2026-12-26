// SPDX-License-Identifier: Apache-2.0
#include "choice.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <format>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiNodeId;

CheckBox::CheckBox(ui::UiTree& tree, UiNodeId parent, const std::string& id, std::string title,
                   bool on)
    : tree_(&tree), id_(id) {
    Kit kit(tree);
    const auto button = kit.row(parent, id);
    box_ = kit.add(button, {.id = id + "-box",
                            .width = 14,
                            .height = 14,
                            .textStyle = {theme::kOnAccent},
                            .iconSize = 12});
    kit.text(button, id + "-title", std::move(title));
    set(on);
}

void CheckBox::set(bool on) {
    on_ = on;
    tree_->setPaint(box_, {.fill = on ? theme::kAccent : theme::kField,
                           .border = on ? theme::kAccent : theme::kThumb,
                           .radius = theme::kRadius,
                           .borderWidth = 1.0F});
    tree_->setIcon(box_, on ? icons::kCheck : ui::UiIcon{});
}

bool CheckBox::handle(const ui::UiEvent& event) {
    if (event.id != id_ || event.kind != ui::UiEventKind::Activate) {
        return false;
    }
    set(!on_);
    return true;
}

Choice::Choice(ui::UiTree& tree, UiNodeId parent, std::string id, Look look,
               const std::vector<Option>& options, std::size_t selected)
    : tree_(&tree), id_(std::move(id)), look_(look) {
    Kit kit(tree);
    const bool tabs = look == Look::Tabs;
    const auto frame = kit.add(
        parent, {.id = id_,
                 .style = {.padding = tabs ? 0.0F : 2.0F,
                           .gap = 2,
                           .direction = UiDirection::Row,
                           .crossAlign = UiAlign::Center},
                 .paint = {.fill = tabs ? 0U : theme::kField, .radius = theme::kRadius + 1}});
    for (std::size_t i = 0; i < options.size(); ++i) {
        const std::string name = std::format("{}-{}", id_, i);
        Cell cell;
        cell.button = kit.add(frame, {.kind = ui::UiKind::Button,
                                      .id = name,
                                      .height = tabs ? 30.0F : theme::kRow - 4.0F,
                                      .transition = theme::kFade});
        const auto content = kit.add(cell.button, {.id = name + "-content",
                                                   .style = {.paddingX = 10,
                                                             .gap = 5,
                                                             .grow = 1,
                                                             .direction = UiDirection::Row,
                                                             .mainAlign = UiAlign::Center,
                                                             .crossAlign = UiAlign::Center}});
        if (!options[i].icon.empty()) {
            cell.icon = kit.icon(content, name + "-icon", options[i].icon);
        }
        cell.title = kit.text(content, name + "-title", options[i].title);
        if (tabs) {
            cell.line = kit.add(cell.button, {.id = name + "-line", .height = 2});
        }
        cells_.push_back(cell);
    }
    set(selected);
}

void Choice::set(std::size_t selected) {
    selected_ = selected;
    for (std::size_t i = 0; i < cells_.size(); ++i) {
        const Cell& cell = cells_[i];
        const bool on = i == selected;
        const std::uint32_t color = on ? theme::kPrimary : theme::kSecondary;
        const bool raised = on && look_ == Look::Segments;
        tree_->setPaint(cell.button, {.fill = raised ? theme::kButtonRaised : 0U,
                                      .accent = theme::kAccent,
                                      .radius = theme::kRadius,
                                      .hover = raised ? theme::kButtonRaised : theme::kRaised});
        tree_->setTextColor(cell.title, color);
        tree_->setTextColor(cell.icon, on ? theme::kAccent : color);
        tree_->setPaint(cell.line, {.fill = on ? theme::kAccent : 0U});
    }
}

bool Choice::handle(const ui::UiEvent& event) {
    if (event.kind != ui::UiEventKind::Activate) {
        return false;
    }
    const UiNodeId button = tree_->find(event.id);
    for (std::size_t i = 0; i < cells_.size(); ++i) {
        if (cells_[i].button == button && i != selected_) {
            set(i);
            return true;
        }
    }
    return false;
}

} // namespace kagami::widgets
