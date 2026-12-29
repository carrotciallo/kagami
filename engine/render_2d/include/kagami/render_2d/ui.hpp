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
/// How the pointer drags a button (UiEventKind::Drag).
enum class UiDrag : std::uint8_t {
    None,
    Horizontal,
    Vertical,
    Corner, ///< Both ways, as the lower right corner of something.
    Move    ///< Both ways.
};
/// What a node with `keys` reports. Enter and Space come as Activate.
enum class UiKey : std::uint8_t { Left, Right, Up, Down, PageUp, PageDown, Home, End };

struct UiTextRun {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    TextStyle style;
    std::vector<FontId> fallback;
};

/// sRGB colors 0xRRGGBBAA at the corners, mixed as encoded values. All have the alpha of the first.
struct UiGradient {
    std::uint32_t topLeft = 0;
    std::uint32_t topRight = 0;
    std::uint32_t bottomLeft = 0;
    std::uint32_t bottomRight = 0;
};

/// A line through values from 0 (bottom) to 1 (top), at even steps from the left edge of a node to
/// the right one. NaN leaves a gap; a value between two gaps is a dot.
struct UiPlot {
    std::vector<float> values;
    std::uint32_t color = 0xFFFFFFFFU;
    float width = 1.0F; ///< Logical pixels.
};

/// In logical pixels from the top-left corner of a node.
struct UiLine {
    float fromX = 0.0F;
    float fromY = 0.0F;
    float toX = 0.0F;
    float toY = 0.0F;
    std::uint32_t color = 0xFFFFFFFFU;
    float width = 1.0F;
};

/// Overrides of a kind's built-in look. Colors are sRGB 0xRRGGBBAA, lengths logical pixels.
struct UiPaint {
    std::optional<std::uint32_t> fill;
    std::optional<std::uint32_t> border;
    std::optional<std::uint32_t> accent; ///< "On" part of a toggle or slider; ring of the focus.
    std::optional<float> radius;
    std::optional<float> borderWidth;
    std::optional<std::uint32_t> hover; ///< Fill under the pointer; none is a lighter fill.
    /// A bar that shows how far a list or scroll node is scrolled, and that the pointer drags.
    std::optional<std::uint32_t> thumb;
    std::optional<UiGradient> gradient; ///< In place of the fill.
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
    UiIcon icon;               ///< In the middle of the node, in the color of textStyle.
    std::vector<UiPlot> plots; ///< Over the fill, the first one at the bottom.
    std::vector<UiLine> lines; ///< Over the plots.
    float iconSize = kUiIconGrid;
    /// Seconds in which hover, press and a toggle change and the node appears; see advance().
    float transition = 0.0F;
    /// Of a button: what the pointer can carry from it onto a node that accepts the same.
    std::string carries;
    std::string accepts;
    UiDrag drag = UiDrag::None; ///< Of a button.
    bool area = false;          ///< Of a button: a press and its drag report UiEventKind::Point.
    /// Of a list or scroll node: it has the focus in place of the buttons and toggles in it, and
    /// reports UiEventKind::Key. Of a text field: it reports the keys that do not edit one line,
    /// Up, Down, PageUp and PageDown, for a list that follows the text.
    bool keys = false;
    bool contextMenu = false; ///< The right button reports UiEventKind::ContextMenu.
    bool enabled = true;      ///< Otherwise it is dim, with all it holds, and takes no input.
    bool shown =
        true; ///< Otherwise it takes no space, no input and draws nothing. Not of the root.
};

enum class UiEventKind : std::uint8_t {
    Activate,
    ValueChanged,
    FocusChanged,
    Submit,
    /// The value is the way since the last event in logical pixels, to the right or down: a float,
    /// or a UiPoint for the drags that go both ways.
    Drag,
    DragEnd,     ///< Comes in place of Activate. Also ends a carry, dropped or not.
    DoubleClick, ///< Of a button; after the second Activate.
    ContextMenu,
    CarryStart, ///< The pointer has picked up what the button carries.
    Drop,       ///< Onto this node; the value is the id of the button that was carried.
    Closed,     ///< A popup, but not by setShown() or remove().
    Shortcut,   ///< The id is the one given to addShortcut().
    Point,      ///< The value is the UiPoint of the pointer in the node.
    Key         ///< The value is a UiKey.
};
/// In a node, (0, 0) is its top-left corner and (1, 1) the bottom-right one.
struct UiPoint {
    float x = 0.0F;
    float y = 0.0F;
    friend bool operator==(const UiPoint&, const UiPoint&) = default;
};
using UiValue = std::variant<std::monostate, bool, float, std::string, UiPoint, UiKey>;

struct UiEvent {
    UiEventKind kind{};
    std::string id;
    UiValue value;
};

enum class UiPopupKind : std::uint8_t {
    Menu,   ///< A press beside it or Escape closes it.
    Dialog, ///< Keeps all input from the rest; Escape closes it.
    Hint    ///< Takes no input.
};
enum class UiPlacement : std::uint8_t {
    Below,   ///< Above the anchor if there is no room. A menu is at least as wide as it.
    Beside,  ///< At the right of the anchor, or else at its left.
    Pointer, ///< Where the pointer was when it opened; a hint follows the pointer.
    Window   ///< All of the window. The node centers its content and darkens the rest.
};
struct UiPopup {
    UiPopupKind kind = UiPopupKind::Menu;
    UiPlacement placement = UiPlacement::Below;
    UiNodeId anchor;  ///< Of Below and Beside.
    float gap = 2.0F; ///< Logical pixels between the anchor or the pointer and the popup.
};

struct UiModifiers {
    bool control = false;
    bool shift = false;
    bool alt = false;
    friend bool operator==(const UiModifiers&, const UiModifiers&) = default;
};

/// A child of a list and the row it stands in.
struct UiListRow {
    UiNodeId node;
    std::size_t row = 0;
};

class UiTree {
public:
    /// The font library outlives the tree. The font chain is copied. `numbers` is a font with
    /// digits of one width for the nodes that ask for numberFont().
    UiTree(const FontLibrary& fonts, std::span<const FontId> fallback, std::uint32_t capacity,
           std::optional<FontId> numbers = {});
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
    [[nodiscard]] UiNodeId root() const;
    bool setStyle(UiNodeId id, const UiStyle& style);
    bool setText(UiNodeId id, std::string text);
    bool setTextColor(UiNodeId id, std::uint32_t color);
    bool setPaint(UiNodeId id, const UiPaint& paint);
    bool setShadow(UiNodeId id, const UiShadow& shadow);
    bool setIcon(UiNodeId id, UiIcon icon);
    /// The name of an image; until the store has it, the node draws nothing.
    bool setImage(UiNodeId id, std::string image);
    bool setPlots(UiNodeId id, std::vector<UiPlot> plots);
    bool setLines(UiNodeId id, std::vector<UiLine> lines);
    /// Puts the children of a node into this order. False unless `children` are exactly those.
    bool setOrder(UiNodeId id, std::span<const UiNodeId> children);
    [[nodiscard]] std::optional<FontId> numberFont() const;
    /// Physical pixels in a logical one, as of the latest layout().
    [[nodiscard]] float scale() const;
    /// Lays every text out again with another font chain, which is copied.
    void setFallback(std::span<const FontId> fallback);
    bool setValue(UiNodeId id, float value);
    /// Hiding also ends focus, hover and pointer capture inside the node. False for the root.
    bool setShown(UiNodeId id, bool shown);
    /// Disabling also ends focus, hover and pointer capture inside the node.
    bool setEnabled(UiNodeId id, bool enabled);
    bool setScroll(UiNodeId id, float logicalOffset);
    /// Gives a list `count` rows, of which only some have a node; setRows() tells which.
    bool setRowCount(UiNodeId list, std::size_t count);
    /// Orders the children of such a list and gives them their rows. False unless `rows` has all
    /// of them and nothing else.
    bool setRows(UiNodeId list, std::span<const UiListRow> rows);
    /// The rows of a list to have nodes for, at its size in the last layout().
    [[nodiscard]] UiRows rowsInView(UiNodeId list) const;
    /// Scrolls a list as little as it takes to show all of `row`.
    bool revealRow(UiNodeId list, std::size_t row);
    bool setNeighbor(UiNodeId id, UiNav direction, UiNodeId neighbor);

    /// Width, height and all exposed rectangles are framebuffer pixels.
    void layout(platform::ResizeEvent viewport);
    [[nodiscard]] std::optional<UiRect> rect(UiNodeId id) const;
    /// True if the last layout() left some of rect() inside the clips of its ancestors.
    [[nodiscard]] bool visible(UiNodeId id) const;
    /// Whether neither it nor an ancestor is disabled.
    [[nodiscard]] bool enabled(UiNodeId id) const;
    [[nodiscard]] UiNodeId hitTest(float x, float y) const;
    /// Of a text field: the layout of UiTextField::display().
    [[nodiscard]] const TextLayout* textLayout(UiNodeId id) const;
    [[nodiscard]] const platform::Preedit* preedit(UiNodeId id) const;
    [[nodiscard]] UiNodeId focused() const;
    [[nodiscard]] UiNodeId hovered() const;
    [[nodiscard]] UiNodeId captured() const;
    /// Where the pointer is in a node, outside 0 to 1 when beside it. None before a layout().
    [[nodiscard]] std::optional<UiPoint> pointerIn(UiNodeId id) const;
    /// AltGr is none of them.
    [[nodiscard]] UiModifiers modifiers() const;
    /// What a drop of the carried button would go onto.
    [[nodiscard]] UiNodeId dropTarget() const;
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

    /// Shows a hidden child of the root above everything opened before; its style places it no
    /// more. A Scroll node takes the size of its content, as far as the window has the room. Menus
    /// and dialogs take the focus, and give it back when they close. False for another node or one
    /// that is open. layout() puts it into place.
    bool openPopup(UiNodeId id, const UiPopup& popup);
    /// With everything opened after it, unless it is a hint. False if it is not open.
    bool closePopup(UiNodeId id);
    /// Reports UiEventKind::Shortcut for `key`, as labelled on the user's keyboard. A focused text
    /// field takes what it types and edits with first, and popups hold shortcuts back.
    void addShortcut(platform::KeyCode key, UiModifiers modifiers, std::string id);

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
