// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>

#include <array>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace kagami::editor {

/// The tokens of RFC 0006 §6.
namespace theme {
inline constexpr std::uint32_t kHeader = 0x1C1C1CFFU;
inline constexpr std::uint32_t kPanel = 0x242424FFU;
inline constexpr std::uint32_t kSection = 0x2C2C2CFFU;
inline constexpr std::uint32_t kField = 0x181818FFU;
inline constexpr std::uint32_t kRaised = 0x383838FFU; ///< Under the pointer.
inline constexpr std::uint32_t kEdge = 0x3E3E3EFFU;
inline constexpr std::uint32_t kPrimary = 0xEDEDEDFFU;
inline constexpr std::uint32_t kText = 0xD6D6D6FFU;
inline constexpr std::uint32_t kSecondary = 0xA4A4A4FFU;
inline constexpr std::uint32_t kAccent = 0xF0AD45FFU;
inline constexpr std::uint32_t kSelected = 0x4A3817FFU; ///< Accent under a row.
inline constexpr std::uint32_t kSelectedText = 0xFFD28AFFU;
inline constexpr std::uint32_t kAxisX = 0xE5736DFFU;
inline constexpr std::uint32_t kAxisY = 0x86C566FFU;
inline constexpr std::uint32_t kAxisZ = 0x719DF2FFU;
inline constexpr float kFont = 12.0F;
inline constexpr float kRow = 24.0F;
inline constexpr float kFade = 0.12F; ///< Seconds.
inline constexpr render_2d::UiShadow kFloating{
    .color = 0x00000080U, .blur = 28.0F, .offsetY = 8.0F};
} // namespace theme

namespace icons {
using render_2d::UiIcon;
extern const UiIcon kSearch;
extern const UiIcon kOpen;   ///< Chevron down.
extern const UiIcon kClosed; ///< Chevron right.
extern const UiIcon kCheck;
extern const UiIcon kExpand;
extern const UiIcon kRevert;
extern const UiIcon kModel;
extern const UiIcon kSun;
extern const UiIcon kSpot;
extern const UiIcon kRect;
extern const UiIcon kEntity;
} // namespace icons

/// Adds nodes in the look of the theme.
class Kit {
public:
    explicit Kit(render_2d::UiTree& tree) : tree_(&tree) {}
    render_2d::UiNodeId add(render_2d::UiNodeId parent, render_2d::UiNodeDesc desc);
    render_2d::UiNodeId text(render_2d::UiNodeId parent, std::string id, std::string text,
                             std::uint32_t color = theme::kText, float width = 0.0F);
    render_2d::UiNodeId icon(render_2d::UiNodeId parent, std::string id, render_2d::UiIcon icon,
                             std::uint32_t color = theme::kSecondary);
    /// A button without a frame that takes children in a row.
    render_2d::UiNodeId row(render_2d::UiNodeId parent, std::string id, float height = theme::kRow);
    /// Takes the room that is left in a row or column.
    void spacer(render_2d::UiNodeId parent, std::string id);

private:
    render_2d::UiTree* tree_;
};

/// Speeds of a drag: a tenth with Shift, tenfold with Control.
struct DragSpeed {
    bool fine = false;
    bool coarse = false;
};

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
    /// True if the user changed the value.
    [[nodiscard]] bool handle(const render_2d::UiEvent& event, DragSpeed speed);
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

} // namespace kagami::editor
