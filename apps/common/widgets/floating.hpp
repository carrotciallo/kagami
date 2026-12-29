// SPDX-License-Identifier: Apache-2.0
#pragma once

// What appears above everything else and goes again.

#include "kit.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace kagami::widgets {

/// Says what a control does while the pointer rests on it.
class Hints {
public:
    explicit Hints(render_2d::UiTree& tree);
    void add(render_2d::UiNodeId control, std::string text, std::string key = {});
    /// True if a hint came or went.
    bool update(float seconds);

private:
    struct Hint {
        render_2d::UiNodeId control;
        std::string text;
        std::string key;
    };
    [[nodiscard]] const Hint* underPointer() const;

    render_2d::UiTree* tree_;
    render_2d::UiNodeId popup_;
    render_2d::UiNodeId text_;
    render_2d::UiNodeId key_;
    std::vector<Hint> hints_;
    render_2d::UiNodeId over_;
    float rested_ = 0.0F;  ///< Seconds that the pointer has been over it.
    bool pressed_ = false; ///< Who presses a control knows it.
};

/// A question that has to be answered before anything else.
class Dialog {
public:
    struct Button {
        std::string id;
        std::string title;
        ButtonLook look = ButtonLook::Normal;
    };
    /// The first button gives up, as Escape does. The last one has the focus at first, unless it
    /// loses work; then the first one has it.
    Dialog(render_2d::UiTree& tree, std::string id, std::string title, std::string text,
           std::vector<Button> buttons);

    void open();
    /// The same with other words and, if `input` has a value, a text field that starts with it.
    /// Enter in the field answers with the last button.
    void ask(std::string title, std::string text, std::optional<std::string> input = std::nullopt);
    /// What the field holds.
    [[nodiscard]] std::string input() const;
    [[nodiscard]] bool isOpen() const { return open_; }
    /// The id of the button that answered.
    [[nodiscard]] std::optional<std::string> handle(const render_2d::UiEvent& event);

private:
    render_2d::UiTree* tree_;
    std::string id_;
    render_2d::UiNodeId popup_;
    render_2d::UiNodeId panel_;
    render_2d::UiNodeId field_;
    std::vector<Button> buttons_;
    bool open_ = false;
};

/// Short messages at the lower right that go by themselves.
class Toasts {
public:
    enum class Tone : std::uint8_t { Info, Good, Warning, Danger };

    explicit Toasts(render_2d::UiTree& tree);
    void show(std::string text, Tone tone);
    /// True if a message went.
    bool update(float seconds);

private:
    struct Toast {
        render_2d::UiNodeId node;
        float left = 0.0F; ///< Seconds.
    };
    void remove(std::size_t count); ///< The oldest ones.

    render_2d::UiTree* tree_;
    render_2d::UiNodeId popup_;
    std::vector<Toast> toasts_; ///< Oldest first.
    std::uint32_t shown_ = 0;   ///< So far, for the ids.
};

} // namespace kagami::widgets
