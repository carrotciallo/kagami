// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "theme.hpp"

#include <kagami/render_2d/ui.hpp>

#include <limits>
#include <optional>
#include <string>

namespace kagami::widgets {

/// A number that a drag to the side changes and a click opens as text.
class NumberField {
public:
    struct Desc {
        std::string id;
        std::string label;
        std::uint32_t labelColor = theme::kSecondary;
        double step = 0.01; ///< Of one logical pixel; with `relative`, as a share of the value.
        int decimals = 3;
        double least = std::numeric_limits<double>::lowest();
        double most = std::numeric_limits<double>::max();
        bool relative = false;
    };
    NumberField(render_2d::UiTree& tree, render_2d::UiNodeId parent, Desc desc);

    [[nodiscard]] double value() const { return value_; }
    /// Also ends typing.
    void set(double value);
    /// True if the user changed the value. A drag has a tenth of its speed with Shift and tenfold
    /// speed with Control.
    [[nodiscard]] bool handle(const render_2d::UiEvent& event);
    /// Ends typing without a change. False if nobody typed.
    bool cancel();

private:
    void show();
    void edit();
    [[nodiscard]] bool finish();
    [[nodiscard]] bool change(double value);
    [[nodiscard]] std::string format() const;

    render_2d::UiTree* tree_;
    Desc desc_;
    render_2d::UiNodeId button_;
    render_2d::UiNodeId text_;
    render_2d::UiNodeId input_;
    double value_ = 0.0;
    std::optional<double> dragged_; ///< Before rounding.
    bool typing_ = false;
};

/// A text field that filters a list, with a button that empties it.
class SearchField {
public:
    SearchField(render_2d::UiTree& tree, render_2d::UiNodeId parent, const std::string& id,
                std::string placeholder);

    [[nodiscard]] const std::string& text() const { return text_; }
    /// True if the user changed the text.
    [[nodiscard]] bool handle(const render_2d::UiEvent& event);

private:
    void show(bool focused);

    render_2d::UiTree* tree_;
    std::string id_;
    render_2d::UiNodeId frame_;
    render_2d::UiNodeId input_;
    render_2d::UiNodeId clear_;
    std::string text_;
};

} // namespace kagami::widgets
