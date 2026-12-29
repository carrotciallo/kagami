// SPDX-License-Identifier: Apache-2.0
#include "agents_panel.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>

namespace kagami::editor {
namespace {

namespace icons = widgets::icons;
namespace theme = widgets::theme;
namespace ui = render_2d;
using widgets::ButtonLook;
using widgets::Table;

/// What a button gives the selected agent.
struct Choice {
    std::string_view id;
    std::string_view english;
    std::string_view chinese;
    std::string_view means;
    std::string_view meansChinese;
    AgentAccess access;
};
constexpr std::array kChoices{
    Choice{"agents-look", "Look", "查看", "Sees the scene and takes pictures", "可查看场景和截图",
           AgentAccess::Look},
    Choice{"agents-edit", "Edit", "编辑", "Also edits the scene; you can undo it",
           "还可编辑场景，你可以撤销", AgentAccess::Edit},
    Choice{"agents-files", "Save", "保存", "Also saves the scene and imports files",
           "还可保存场景和导入文件", AgentAccess::Files},
    Choice{"agents-refuse", "Refuse", "拒绝", "Gets no answers", "不予答复", AgentAccess::Refused},
};

[[nodiscard]] std::string nameOf(AgentAccess access, Language language) {
    if (access == AgentAccess::Asked) {
        return say(language, "Waits for your answer", "等待你的答复");
    }
    const auto& choice = *std::ranges::find(kChoices, access, &Choice::access);
    return say(language, choice.means, choice.meansChinese);
}

[[nodiscard]] ui::UiIcon iconOf(AgentAccess access) {
    switch (access) {
    case AgentAccess::Asked:
        return icons::kWarning;
    case AgentAccess::Look:
    case AgentAccess::Edit:
    case AgentAccess::Files:
        return icons::kCheck;
    case AgentAccess::Refused:
        return icons::kClose;
    }
    std::unreachable();
}

[[nodiscard]] ui::UiStyle rowStyle() {
    return {.paddingX = 8,
            .gap = 8,
            .minHeight = 36,
            .direction = ui::UiDirection::Row,
            .crossAlign = ui::UiAlign::Center};
}

} // namespace

AgentsPanel::AgentsPanel(ui::UiTree& tree, ui::UiNodeId parent, widgets::Hints& hints,
                         Language language)
    : tree_(&tree), language_(language) {
    widgets::Kit kit(tree);
    const auto panel = kit.add(parent, {.id = "agents", .style = {.grow = 1}});
    const auto join = kit.add(panel, {.id = "agents-join", .style = rowStyle()});
    kit.text(join, "agents-join-label", say(language, "MCP server command", "MCP 服务器命令"),
             theme::kSecondary);
    hints.add(kit.button(join, "agents-copy", say(language, "Copy", "复制"), ButtonLook::Quiet),
              say(language, "An MCP client that starts this command joins this editor",
                  "启动这条命令的 MCP 客户端会接入当前编辑器"));
    kit.number(join, "agents-command", "");
    const auto list = kit.add(panel, {.id = "agents-list", .style = {.grow = 1}});
    rows_ = std::make_unique<Table>(
        tree, list,
        Table::Desc{
            .id = "agent",
            .columns = {
                {.title = say(language, "Agent", "Agent")},
                {.title = say(language, "Access", "权限"), .width = 260},
                {.title = say(language, "Waiting", "排队消息"), .width = 90, .number = true}}});
    const auto choice = kit.add(panel, {.id = "agents-choice", .style = rowStyle()});
    for (const Choice& each : kChoices) {
        const auto button = kit.button(
            choice, std::string(each.id), say(language, each.english, each.chinese),
            each.access == AgentAccess::Refused ? ButtonLook::Danger : ButtonLook::Normal);
        hints.add(button, say(language, each.means, each.meansChinese));
    }
    kit.spacer(choice, "agents-choice-space");
    kit.button(choice, "agents-disconnect", say(language, "Disconnect", "断开"), ButtonLook::Quiet);
    showChoice();
}

void AgentsPanel::setCommand(const std::string& command) {
    tree_->setText(tree_->find("agents-command"),
                   command.empty() ? say(language_, "Open a project first", "请先打开项目")
                                   : command);
    tree_->setEnabled(tree_->find("agents-copy"), !command.empty());
    stale_ = true;
}

void AgentsPanel::setAgents(std::vector<Agent> agents) {
    if (agents == agents_) {
        return;
    }
    agents_ = std::move(agents);
    std::vector<Table::Row> rows;
    rows.reserve(agents_.size());
    for (const Agent& agent : agents_) {
        rows.push_back({.key = agent.id,
                        .cells = {agent.name, nameOf(agent.access, language_),
                                  agent.waiting == 0 ? "" : std::to_string(agent.waiting)},
                        .icon = iconOf(agent.access)});
    }
    rows_->setRows(std::move(rows));
    // One that asks comes first, unless the user looks at another.
    if (const auto asks = std::ranges::find(agents_, AgentAccess::Asked, &Agent::access);
        rows_->selection().empty() && !agents_.empty()) {
        rows_->select(asks != agents_.end() ? asks->id : agents_.front().id);
    }
    stale_ = true;
}

void AgentsPanel::showChoice() {
    const auto chosen = rows_->selection().empty()
                            ? agents_.end()
                            : std::ranges::find(agents_, *rows_->selection().begin(), &Agent::id);
    for (const Choice& choice : kChoices) {
        tree_->setEnabled(tree_->find(choice.id),
                          chosen != agents_.end() && chosen->access != choice.access);
    }
    tree_->setEnabled(tree_->find("agents-disconnect"), chosen != agents_.end());
}

bool AgentsPanel::update() {
    const bool changed = std::exchange(stale_, false);
    if (changed) {
        showChoice();
    }
    return rows_->update() || changed;
}

bool AgentsPanel::handle(const ui::UiEvent& event) {
    if (event.kind == ui::UiEventKind::Activate) {
        if (event.id == "agents-copy") {
            actions_.emplace_back(CopyText{tree_->describe(tree_->find("agents-command"))->text});
            return true;
        }
        const auto chosen =
            rows_->selection().empty() ? std::nullopt : std::optional(*rows_->selection().begin());
        if (chosen && event.id == "agents-disconnect") {
            actions_.emplace_back(AgentAction{.agent = *chosen, .access = std::nullopt});
            return true;
        }
        for (const Choice& choice : kChoices) {
            if (chosen && event.id == choice.id) {
                actions_.emplace_back(AgentAction{.agent = *chosen, .access = choice.access});
                return true;
            }
        }
    }
    const bool used = rows_->handle(event).has_value();
    stale_ = stale_ || used;
    return used;
}

} // namespace kagami::editor
