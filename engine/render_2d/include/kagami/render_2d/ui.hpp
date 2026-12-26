// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/handle.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/render_2d/ui_icon.hpp>
#include <kagami/render_2d/ui_layout.hpp>
#include <kagami/render_2d/ui_text_field.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::render_2d {

class QuadBatcher;

using UiNodeId = Handle<struct UiNodeTag>;
enum class UiKind : std::uint8_t {
    Box,
    Text,
    Image,
    Button,
    Toggle,
    Slider,
    TextField,
    List,
    Scroll
};
enum class UiNav : std::uint8_t { Left, Right, Up, Down };

struct UiTextRun {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    TextStyle style;
    std::vector<FontId> fallback;
};

/// Overrides of a kind's built-in look. Colors are sRGB 0xRRGGBBAA, lengths logical pixels.
struct UiPaint {
    std::optional<std::uint32_t> fill;
    std::optional<std::uint32_t> border;
    std::optional<std::uint32_t> accent; ///< "On" part of a toggle or slider; ring of the focus.
    std::optional<float> radius;
    std::optional<float> borderWidth;
    std::optional<std::uint32_t> hover; ///< Fill under the pointer; none is a lighter fill.
    std::optional<std::uint32_t> thumb; ///< Shows how far a list or scroll node is scrolled.
};

/// Falls below the node, blurred over `blur` logical pixels.
struct UiShadow {
    std::uint32_t color = 0;
    float blur = 0.0F;
    float offsetY = 0.0F;
};

/// The parts of an image that keep their size, in pixels of the image. They draw as many logical
/// pixels wide; the rest stretches between them (nine-slice).
struct UiSlice {
    float left = 0.0F;
    float top = 0.0F;
    float right = 0.0F;
    float bottom = 0.0F;
};

struct UiNodeDesc {
    UiKind kind = UiKind::Box;
    std::string id;
    UiStyle style;
    float width = 0.0F; ///< Preferred logical width; zero lets layout measure text.
    float height = 0.0F;
    std::string text;    ///< Of text nodes, text fields and buttons.
    TextStyle textStyle; ///< Outside textRuns, which text fields ignore.
    std::vector<UiTextRun> textRuns;
    std::optional<FontId> font; ///< Tried before the chain of the tree.
    std::uint32_t maxLines = 0; ///< More text ends in an ellipsis; 0 for any number of lines.
    TextAlign textAlign = TextAlign::Start; ///< Button labels are always centered.
    UiPaint paint;
    std::string image; ///< Name in the ImageStore of the batcher.
    UiSlice slice;
    platform::TextInputPurpose purpose = platform::TextInputPurpose::Normal;
    float value = 0.0F;      ///< Toggle 0/1, slider normalized to [0,1].
    float rowHeight = 24.0F; ///< Logical height of fixed list rows.
    std::string placeholder; ///< Of an empty text field.
    std::uint32_t placeholderColor = 0x808080FFU;
    UiShadow shadow;
    UiIcon icon; ///< In the middle of the node, in the color of textStyle.
    float iconSize = kUiIconGrid;
    /// Seconds in which hover, press and a toggle change and the node appears; see advance().
    float transition = 0.0F;
    bool draggable = false; ///< Of a button: the pointer drags it (UiEventKind::Drag).
    bool shown =
        true; ///< Otherwise it takes no space, no input and draws nothing. Not of the root.
};

enum class UiEventKind : std::uint8_t {
    Activate,
    ValueChanged,
    FocusChanged,
    Submit,
    Drag,   ///< The value is the way to the right since the last event, in logical pixels.
    DragEnd ///< Comes in place of Activate.
};
using UiValue = std::variant<std::monostate, bool, float, std::string>;

struct UiEvent {
    UiEventKind kind{};
    std::string id;
    UiValue value;
};

class UiTree {
public:
    /// The font library outlives the tree. The font chain is copied.
    UiTree(const FontLibrary& fonts, std::span<const FontId> fallback, std::uint32_t capacity);
    ~UiTree();
    UiTree(const UiTree&) = delete;
    UiTree& operator=(const UiTree&) = delete;
    UiTree(UiTree&&) noexcept;
    UiTree& operator=(UiTree&&) noexcept;

    /// An invalid parent creates the one document root.
    [[nodiscard]] Result<UiNodeId> add(UiNodeId parent, UiNodeDesc desc);
    bool remove(UiNodeId id);
    [[nodiscard]] UiNodeId find(std::string_view id) const;
    [[nodiscard]] const UiNodeDesc* describe(UiNodeId id) const;
    /// Every node in document order, parents before their children.
    [[nodiscard]] std::vector<UiNodeId> nodes() const;
    [[nodiscard]] UiNodeId parent(UiNodeId id) const;
    bool setStyle(UiNodeId id, const UiStyle& style);
    bool setText(UiNodeId id, std::string text);
    bool setTextColor(UiNodeId id, std::uint32_t color);
    bool setPaint(UiNodeId id, const UiPaint& paint);
    bool setShadow(UiNodeId id, const UiShadow& shadow);
    bool setIcon(UiNodeId id, UiIcon icon);
    /// Lays every text out again with another font chain, which is copied.
    void setFallback(std::span<const FontId> fallback);
    bool setValue(UiNodeId id, float value);
    /// Hiding also ends focus, hover and pointer capture inside the node. False for the root.
    bool setShown(UiNodeId id, bool shown);
    bool setScroll(UiNodeId id, float logicalOffset);
    bool setNeighbor(UiNodeId id, UiNav direction, UiNodeId neighbor);

    /// Width, height and all exposed rectangles are framebuffer pixels.
    void layout(platform::ResizeEvent viewport);
    [[nodiscard]] std::optional<UiRect> rect(UiNodeId id) const;
    /// True if the last layout() left some of rect() inside the clips of its ancestors.
    [[nodiscard]] bool visible(UiNodeId id) const;
    [[nodiscard]] UiNodeId hitTest(float x, float y) const;
    /// Of a text field: the layout of UiTextField::display().
    [[nodiscard]] const TextLayout* textLayout(UiNodeId id) const;
    [[nodiscard]] const platform::Preedit* preedit(UiNodeId id) const;
    [[nodiscard]] UiNodeId focused() const;
    [[nodiscard]] UiNodeId hovered() const;
    [[nodiscard]] UiNodeId captured() const;
    /// Without it, only the keyboard and the gamepad show the ring of the focus, and a text field
    /// shows its focus by the color of its border.
    void setPointerFocusRing(bool shown);
    [[nodiscard]] std::size_t lastLayoutVisits() const;
    [[nodiscard]] std::size_t lastLayoutShapes() const;

    /// Moves the transitions on by `seconds`. True while draw() gives another picture than before.
    bool advance(float seconds);
    /// Adds the tree's quads to `batcher` in paint order, from the last layout(). An image the
    /// batcher does not have shows as magenta.
    void draw(QuadBatcher& batcher) const;

    /// True if gameplay must not receive this event. Gamepad commands are press edges.
    bool route(const platform::WindowEventPayload& event);
    bool gamepad(platform::GamepadButton button);
    /// Without an event of input, as for the first button of a page. False if `id` cannot have it.
    bool focus(UiNodeId id);
    /// Selects all text of a text field.
    bool selectAll(UiNodeId id);
    /// Focuses a visible button, toggle or text field and presses it, as gamepad South would.
    [[nodiscard]] Result<void> activate(UiNodeId id);
    [[nodiscard]] std::vector<UiEvent> takeEvents();
    /// Once a frame, after layout(): hands text input, copied text, the wish to paste and the shape
    /// of the pointer to the window. No other function calls the window.
    void sync(platform::Window& window);
    /// The part of sync() for text input; present after a change.
    [[nodiscard]] std::optional<platform::TextInputState> takeTextInputState();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::render_2d
