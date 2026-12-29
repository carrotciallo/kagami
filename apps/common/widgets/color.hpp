// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "fields.hpp"

#include <kagami/render_2d/ui.hpp>

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::widgets {

/// Linear Rec.709, each part from 0 to 1. Colors of another space are for the owner to convert.
using Color = std::array<double, 3>;

/// The text #RRGGBB of the sRGB color.
[[nodiscard]] std::string toHex(const Color& color);
/// Of such a text; the # may be missing.
[[nodiscard]] std::optional<Color> fromHex(std::string_view text);

/// A button in one color that opens a picker beside it.
class ColorField {
public:
    ColorField(render_2d::UiTree& tree, render_2d::UiNodeId parent, std::string id,
               const Color& color);

    [[nodiscard]] const Color& color() const { return color_; }
    /// `mixed`: it stands for several colors which differ, and shows none.
    void set(const Color& color, bool mixed = false);
    /// True if the user changed it.
    [[nodiscard]] bool handle(const render_2d::UiEvent& event);
    /// Takes its nodes out of the tree, the picker too. Only its destruction may follow.
    void remove();

private:
    /// Encoded, so that equal steps look alike. All parts are from 0 to 1.
    struct Hsv {
        double hue = 0.0;
        double saturation = 0.0;
        double value = 0.0;
    };
    void addPicker();
    void setHsv(const Hsv& hsv);
    /// The hue of a gray and the saturation of black stay as they were.
    void follow();
    void show();

    render_2d::UiTree* tree_;
    std::string id_;
    render_2d::UiNodeId button_;
    render_2d::UiNodeId swatch_;
    render_2d::UiNodeId text_;
    render_2d::UiNodeId picker_;
    render_2d::UiNodeId pad_; ///< Saturation to the right, value to the top.
    render_2d::UiNodeId padMark_;
    render_2d::UiNodeId hueMark_;
    render_2d::UiNodeId before_;
    render_2d::UiNodeId now_;
    render_2d::UiNodeId hex_;
    std::vector<NumberField> parts_;
    Color color_{};
    Hsv hsv_;
    bool mixed_ = false;
};

} // namespace kagami::widgets
