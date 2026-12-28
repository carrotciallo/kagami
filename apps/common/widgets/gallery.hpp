// SPDX-License-Identifier: Apache-2.0
#pragma once

// Every component in the states that a page can show, to judge the look and for picture tests.

#include "choice.hpp"
#include "commands.hpp"
#include "fields.hpp"
#include "floating.hpp"
#include "menu.hpp"

#include <kagami/render_2d/ui.hpp>

#include <memory>
#include <vector>

namespace kagami::widgets {

class Gallery {
public:
    /// Nodes of a tree with a gallery and nothing else, at most.
    static constexpr std::uint32_t kNodes = 448;

    /// `parent` gives it the size. Hints and messages come from those of the page.
    Gallery(render_2d::UiTree& tree, render_2d::UiNodeId parent, Hints& hints, Toasts& toasts);
    void handle(const render_2d::UiEvent& event);
    /// True if a menu opened or closed.
    bool update(float seconds);

private:
    render_2d::UiNodeId addRow(const std::string& id, std::string title);
    void addButtons(Hints& hints);
    void addChoices();
    void addFields();
    void addFloating();

    render_2d::UiTree* tree_;
    Toasts* toasts_;
    render_2d::UiNodeId page_;
    std::vector<CheckBox> checks_;
    std::vector<Choice> choices_;
    std::vector<Select> selects_;
    std::vector<NumberField> numbers_;
    std::vector<SearchField> searches_;
    Menu menu_;
    Dialog dialog_;
    Palette palette_;
    std::unique_ptr<ToolBar> tools_;
};

} // namespace kagami::widgets
