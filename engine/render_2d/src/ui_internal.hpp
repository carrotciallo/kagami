// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>

#include <unordered_map>

namespace kagami::render_2d {

struct UiNodeRecord {
    UiNodeDesc desc;
    UiNodeId parent;
    std::vector<UiNodeId> children;
    std::vector<UiNodeId> laidOut;
    std::array<UiNodeId, 4> neighbors{};
    std::optional<UiTextField> field;
    std::optional<TextLayout> paragraph;
    std::optional<TextLayout> placeholder; ///< While the field shows no text.
    double shapedScale = 0.0;              ///< Content scale of `paragraph` (0 = stale).
    float shapedWidthPx = 0.0F;            ///< Clamped wrap width in pixels of `paragraph`.
    UiRect logical;
    UiRect pixels;
    UiRect clip;
    float contentHeight = 0.0F;
    float scroll = 0.0F;
    std::optional<std::size_t> rows; ///< Of a list with nodes for some of them only.
    std::size_t row = 0;             ///< Of a child of such a list.
    float textScroll = 0.0F;         ///< Pixels of a text field's paragraph above its box.
    /// The size UiTree::Impl::measure() found for one available width and content scale.
    struct Measured {
        float available = 0.0F;
        double scale = 0.0; ///< Zero: not measured since the last dirty().
        UiLayoutChild size;
    };
    Measured measured;
    double laidOutScale = 0.0; ///< Content scale of `pixels` and `paragraph`.
    bool dirty = true;
    /// Transitions, each from 0 to 1.
    float hovered = 0.0F;
    float pressed = 0.0F;
    float appeared = 1.0F;
    float on = 0.0F;   ///< Of a toggle.
    bool hint = false; ///< The pointer passes through.
};

/// The scroll bar of a node, in pixels.
struct UiScrollBar {
    UiRect thumb;
    float top = 0.0F;    ///< Of the thumb at the start of the content.
    float travel = 0.0F; ///< Of the thumb to the end of the content.
    std::uint32_t color = 0;
};
/// None for a node without a bar or with all its content in view.
[[nodiscard]] std::optional<UiScrollBar> uiScrollBar(const UiNodeRecord& node, float scale);

struct UiTree::Impl {
    Impl(const FontLibrary& fontLibrary, std::span<const FontId> chain, std::uint32_t capacity);

    const FontLibrary* fonts;
    std::vector<FontId> fallback;
    std::optional<FontId> numbers;
    HandlePool<UiNodeRecord, UiNodeTag> nodes;
    std::unordered_map<std::string, UiNodeId> ids;
    UiNodeId root;
    UiNodeId focus;
    UiNodeId hover;
    UiNodeId capture;
    platform::ResizeEvent viewport;
    std::vector<UiEvent> events;
    float mouseX = 0.0F;
    float mouseY = 0.0F;
    std::size_t visits = 0;
    std::size_t shapes = 0;
    std::vector<UiNodeId> moving; ///< Nodes with a transition under way.
    UiNodeId shownHover;          ///< Of the last advance().
    UiNodeId shownPress;
    float dragX = 0.0F; ///< Pointer of the press or of the last Drag event.
    float dragY = 0.0F;
    bool dragging = false;
    bool pointerRing = true;
    bool ring = true; ///< The last input was not the pointer, or it shows the ring as well.
    struct HeldKeys {
        bool leftShift = false;
        bool rightShift = false;
        bool leftControl = false;
        bool rightControl = false;
        bool leftAlt = false;
        bool rightAlt = false;
    };
    HeldKeys held;
    std::uint8_t clicks = 1; ///< Of the captured press.
    UiNodeId target;         ///< Of what the captured button carries.
    float grab = 0.0F;       ///< Of a captured scroll bar: the pointer below the top of its thumb.
    struct Shortcut {
        platform::KeyCode key = platform::KeyCode::Unknown;
        UiModifiers modifiers;
        std::string id;
    };
    std::vector<Shortcut> shortcuts;
    struct Popup {
        UiNodeId id;
        UiPopup desc;
        UiNodeId focus; ///< Before it opened.
        float x = 0.0F; ///< Pointer when it opened, in pixels.
        float y = 0.0F;
    };
    std::vector<Popup> popups; ///< The last one is on top.
    bool textStateDirty = false;
    std::optional<std::string> copied; ///< For the clipboard, at the next sync().
    bool pasteRequested = false;       ///< To ask the window for, at the next sync().
    bool pasting = false;              ///< The focused field waits for the PasteEvent.
    platform::CursorShape cursor = platform::CursorShape::Arrow; ///< Of the last sync().

    void dirty(UiNodeId id);
    /// Whether `id` is `ancestor` or below it.
    [[nodiscard]] bool within(UiNodeId id, UiNodeId ancestor) const;
    void show(UiNodeId id, bool shown);
    void layoutPopups();
    /// Logical, or none if the anchor is gone.
    [[nodiscard]] std::optional<UiRect> popupRect(const Popup& popup);
    void closePopup(std::size_t index);
    void closePopups(std::size_t first); ///< And all above it.
    /// Closes the menus that a press at `under` is beside. True if the press does nothing else.
    bool dismiss(UiNodeId under);
    /// The top menu or dialog, which alone takes keys; null without one.
    [[nodiscard]] const Popup* modalPopup() const;
    /// The node under the pointer, unless a dialog keeps it from input.
    [[nodiscard]] UiNodeId underPointer() const;
    [[nodiscard]] bool canFocus(UiNodeId id) const;
    /// What has the focus for `id`: a node with `keys` around a button or toggle, or `id`.
    [[nodiscard]] UiNodeId focusHolder(UiNodeId id) const;
    /// Its scroll offset, within the rows it has now.
    [[nodiscard]] static float listScroll(const UiNodeRecord& list);
    /// Whether `ordered` holds the children of `node` and nothing else.
    [[nodiscard]] static bool sameChildren(const UiNodeRecord& node,
                                           std::span<const UiNodeId> ordered);
    [[nodiscard]] bool enabled(UiNodeId id) const;
    [[nodiscard]] std::optional<UiRect> pixelsOf(UiNodeId id) const;
    [[nodiscard]] bool visible(UiNodeId id) const;
    /// Ends focus, hover, capture and popups at `id` or below it.
    void release(UiNodeId id);
    void letGo(UiNodeId id); ///< The same without the popups.
    void erase(UiNodeId id);
    void emit(UiEventKind kind, const UiNodeRecord& node, UiValue value = {});
    void setFocus(UiNodeId id);
    void animate(UiNodeId id); ///< Has advance() visit the node.
    /// The node whose fill shows the press of the pointer.
    [[nodiscard]] UiNodeId pressedNode() const;
    [[nodiscard]] UiNodeId hoveredNode() const;
    struct Placement {
        UiNodeId id;
        UiRect logical;
        UiRect clip;
    };

    void visitLayout(UiNodeId id, UiRect logical, UiRect clip);
    void arrange(Placement entry, std::vector<Placement>& pending);
    void placeList(UiNodeRecord& node, UiRect childClip, std::vector<Placement>& pending) const;
    void placeFlow(UiNodeRecord& node, UiRect childClip, std::vector<Placement>& pending);
    /// The logical size a node asks for with `available` width: its own, or else that of its text
    /// or of its children in flow.
    UiLayoutChild measure(UiNodeId id, float available);
    /// Also of nodes without text, which ask for their own size.
    [[nodiscard]] UiLayoutChild measureText(UiNodeRecord& node, float available);
    /// From the measured sizes of its children.
    [[nodiscard]] UiLayoutChild measureContent(const UiNodeRecord& node) const;
    std::optional<TextLayout> shape(const UiNodeRecord& node, float widthPx) const;
    void ensureShaped(UiNodeRecord& node, float widthPx);
    void refreshText(UiNodeRecord& node);
    /// Keeps the caret of an overfull text field inside its box.
    void revealCaret(UiNodeRecord& node) const;
    struct Origin {
        float x = 0.0F;
        float y = 0.0F;
    };
    /// Top-left corner of the node's paragraph, in framebuffer pixels.
    [[nodiscard]] Origin textOrigin(const UiNodeRecord& node) const;
    UiNodeId hit(UiNodeId id, float x, float y) const;
    /// `id` or its nearest ancestor that takes input.
    [[nodiscard]] UiNodeId interactive(UiNodeId id) const;
    void focusables(UiNodeId id, std::vector<UiNodeId>& candidates) const;
    bool activate(UiNodeId id);
    bool navigate(UiNav direction);
    bool tab(bool backwards);
    bool key(const platform::KeyEvent& data);
    /// False if `key` is no modifier.
    bool modifier(platform::KeyCode key, bool pressed);
    [[nodiscard]] UiModifiers modifiers() const;
    /// Of a menu or dialog where nothing has the focus yet.
    bool firstKey(const platform::KeyEvent& data);
    bool nodeKey(UiNodeRecord& node, const platform::KeyEvent& data);
    bool escape();
    /// Held keys edit text and move sliders; they do not press buttons again.
    bool keyRepeat(const platform::KeyRepeatEvent& data);
    bool fieldKey(UiNodeRecord& node, UiTextField& field, const platform::KeyEvent& data);
    [[nodiscard]] const Shortcut* findShortcut(const platform::KeyEvent& data) const;
    /// Copy, cut, paste, undo, redo and select all. False if `key` is none of them.
    bool fieldShortcut(UiTextField& field, platform::KeyCode key, const TextLayout& text);
    [[nodiscard]] platform::CursorShape cursorShape() const;
    void fieldEdited(UiNodeRecord& node, const UiTextField& field);
    bool pointer(const platform::MouseMoveEvent& data);
    bool button(const platform::MouseButtonEvent& data);
    bool wheel(const platform::ScrollEvent& data);
    void slide(UiNodeRecord& node);
    void point(const UiNodeRecord& node);
    /// The nearest node that scrolls and has its bar under the pointer.
    [[nodiscard]] UiNodeId scrollBar(UiNodeId under) const;
    /// Moves the thumb of the captured scroll bar to the pointer.
    void scrollTo(UiNodeRecord& node);
    void drag(const UiNodeRecord& node);
    void carry(const UiNodeRecord& node);
    void press(UiNodeId under, std::uint8_t count);
    void lift(UiNodeId under);
    void endDrag(); ///< Without a drop.
    /// `id` or its nearest ancestor that accepts what the captured button carries.
    [[nodiscard]] UiNodeId accepting(UiNodeId id) const;
    bool contextMenu(UiNodeId under);
    /// Of a slider, by the keyboard and the gamepad.
    void step(UiNodeRecord& slider, UiNav direction);
};

[[nodiscard]] bool uiContains(UiRect rect, float x, float y);
[[nodiscard]] bool uiFocusable(UiKind kind); ///< Those that take presses.
[[nodiscard]] bool uiShowsText(const UiNodeDesc& desc);
[[nodiscard]] float uiTextHeight(const TextLayout& paragraph);

} // namespace kagami::render_2d
