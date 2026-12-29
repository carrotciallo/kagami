// SPDX-License-Identifier: Apache-2.0
#pragma once

// Who is connected to the editor, and what each of them may do (RFC 0006 §3.7).

#include "actions.hpp"
#include "floating.hpp"
#include "labels.hpp"
#include "table.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace kagami::editor {

class AgentsPanel {
public:
    struct Agent {
        std::uint64_t id = 0;
        std::string name;
        AgentAccess access = AgentAccess::Asked;
        std::size_t waiting = 0; ///< Messages without an answer.
        [[nodiscard]] bool operator==(const Agent&) const = default;
    };

    /// Fills `parent`, which is a column with a height of its own.
    AgentsPanel(render_2d::UiTree& tree, render_2d::UiNodeId parent, widgets::Hints& hints,
                Language language);

    /// The command that joins this editor; empty: nobody can, since no project is open.
    void setCommand(const std::string& command);
    void setAgents(std::vector<Agent> agents);
    /// True if the event was for the panel.
    bool handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(). True after a change.
    bool update();
    [[nodiscard]] std::vector<Action> takeActions() { return std::exchange(actions_, {}); }

private:
    /// The buttons say what they do for the selected one.
    void showChoice();

    render_2d::UiTree* tree_;
    Language language_;
    std::vector<Agent> agents_;
    std::unique_ptr<widgets::Table> rows_;
    std::vector<Action> actions_;
    bool stale_ = true;
};

} // namespace kagami::editor
