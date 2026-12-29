// SPDX-License-Identifier: Apache-2.0
#include "console_panel.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <algorithm>
#include <format>

namespace kagami::editor {
namespace {

namespace icons = widgets::icons;
namespace theme = widgets::theme;
namespace ui = render_2d;
using widgets::Table;

[[nodiscard]] ui::UiIcon iconOfLevel(LogLevel level) {
    switch (level) {
    case LogLevel::Info:
        return icons::kInfo;
    case LogLevel::Warn:
        return icons::kWarning;
    case LogLevel::Error:
        return icons::kClose;
    }
    std::unreachable();
}

} // namespace

ConsolePanel::ConsolePanel(ui::UiTree& tree, ui::UiNodeId parent, widgets::Hints& hints,
                           Language language)
    : tree_(&tree) {
    widgets::Kit kit(tree);
    const auto panel = kit.add(parent, {.id = "console", .style = {.grow = 1}});
    const auto head = kit.add(panel, {.id = "console-head",
                                      .style = {.padding = 8,
                                                .gap = 8,
                                                .direction = ui::UiDirection::Row,
                                                .crossAlign = ui::UiAlign::Center}});
    kit.text(head, "console-infos-label", say(language, "Show infos", "显示普通消息"),
             theme::kSecondary);
    kit.toggle(head, "console-infos", infos_);
    kit.spacer(head, "console-space");
    kit.number(head, "console-count", "", theme::kSecondary);
    hints.add(kit.iconButton(head, "console-clear", icons::kClose), say(language, "Clear", "清空"));
    const auto list = kit.add(panel, {.id = "console-list", .style = {.grow = 1}});
    rows_ = std::make_unique<Table>(
        tree, list,
        Table::Desc{.id = "line",
                    .columns = {{.title = say(language, "Message", "消息")},
                                {.title = say(language, "From", "来源"), .width = 200}}});
}

void ConsolePanel::add(Line line) {
    stale_ = true;
    // A script that fails says so in each tick, and others may do the same.
    constexpr std::size_t kRecent = 16;
    const auto recent =
        lines_.end() - static_cast<std::ptrdiff_t>(std::min(kRecent, lines_.size()));
    const auto again = std::find_if(recent, lines_.end(), [&](const Line& said) {
        return said.text == line.text && said.source == line.source && said.file == line.file;
    });
    if (again != lines_.end()) {
        ++again->times;
        return;
    }
    lines_.push_back(std::move(line));
    if (lines_.size() > kMostLines) {
        lines_.pop_front();
        ++first_;
    }
}

void ConsolePanel::clear() {
    first_ += lines_.size();
    lines_.clear();
    stale_ = true;
}

void ConsolePanel::showRows() {
    std::vector<Table::Row> rows;
    rows.reserve(lines_.size());
    std::uint64_t key = first_;
    for (const Line& line : lines_) {
        if (infos_ || line.level != LogLevel::Info) {
            std::string source = line.source;
            if (!line.file.empty()) {
                source = line.file.filename().string();
                source += line.line != 0 ? std::format(":{}", line.line) : "";
            }
            rows.push_back(
                {.key = key,
                 .cells = {line.times == 1 ? line.text
                                           : std::format("({}×) {}", line.times, line.text),
                           std::move(source)},
                 .icon = iconOfLevel(line.level)});
        }
        ++key;
    }
    tree_->setText(tree_->find("console-count"), std::to_string(rows.size()));
    // The newest one stays in view, unless the user looks at another.
    const auto last = rows.empty() ? std::nullopt : std::optional(rows.back().key);
    const bool follow = rows_->selection().empty();
    rows_->setRows(std::move(rows));
    if (last && follow) {
        rows_->reveal(*last);
    }
}

bool ConsolePanel::update() {
    const bool changed = std::exchange(stale_, false);
    if (changed) {
        showRows();
    }
    return rows_->update() || changed;
}

bool ConsolePanel::handle(const ui::UiEvent& event) {
    if (event.id == "console-infos" && event.kind == ui::UiEventKind::ValueChanged) {
        infos_ = std::get<bool>(event.value);
        stale_ = true;
        return true;
    }
    if (event.id == "console-clear" && event.kind == ui::UiEventKind::Activate) {
        clear();
        return true;
    }
    const auto change = rows_->handle(event);
    if (change && change->change == Table::Change::Open && change->row) {
        const Line& line = lines_.at(*change->row - first_);
        if (!line.file.empty()) {
            actions_.emplace_back(OpenFile{.file = line.file, .line = line.line});
        }
    }
    return change.has_value();
}

} // namespace kagami::editor
