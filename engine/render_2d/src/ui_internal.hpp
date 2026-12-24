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
    double shapedScale = 0.0;   ///< Content scale of `paragraph` (0 = stale).
    float shapedWidthPx = 0.0F; ///< Clamped wrap width in pixels of `paragraph`.
    UiRect logical;
    UiRect pixels;
    UiRect clip;
    float contentHeight = 0.0F;
    float scroll = 0.0F;
    float textScroll = 0.0F; ///< Pixels of a text field's paragraph above its box.
    /// The size UiTree::Impl::measure() found for one available width and content scale.
    struct Measured {
        float available = 0.0F;
        double scale = 0.0; ///< Zero: not measured since the last dirty().
        UiLayoutChild size;
    };
    Measured measured;
    double laidOutScale = 0.0; ///< Content scale of `pixels` and `paragraph`.
    bool dirty = true;
};

struct UiTree::Impl {
    Impl(const FontLibrary& fontLibrary, std::span<const FontId> chain, std::uint32_t capacity);

    const FontLibrary* fonts;
    std::vector<FontId> fallback;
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
    bool leftShift = false;
    bool rightShift = false;
    bool textStateDirty = false;

    void dirty(UiNodeId id);
    /// Ends focus, hover and capture at `id` or below it.
    void release(UiNodeId id);
    void erase(UiNodeId id);
    void emit(UiEventKind kind, const UiNodeRecord& node, UiValue value = {});
    void setFocus(UiNodeId id);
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
    /// Held keys edit text and move sliders; they do not press buttons again.
    bool keyRepeat(platform::KeyCode key);
    bool fieldKey(UiNodeRecord& node, UiTextField& field, const platform::KeyEvent& data);
    void fieldEdited(UiNodeRecord& node, const UiTextField& field);
    bool button(const platform::MouseButtonEvent& data);
    bool wheel(const platform::ScrollEvent& data);
    void slide(UiNodeRecord& node);
    /// Of a slider, by the keyboard and the gamepad.
    void step(UiNodeRecord& slider, UiNav direction);
};

[[nodiscard]] bool uiContains(UiRect rect, float x, float y);
[[nodiscard]] bool uiFocusable(UiKind kind);
[[nodiscard]] bool uiShowsText(const UiNodeDesc& desc);
[[nodiscard]] float uiTextHeight(const TextLayout& paragraph);

} // namespace kagami::render_2d
