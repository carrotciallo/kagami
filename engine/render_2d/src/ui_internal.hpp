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
    UiRect logical;
    UiRect pixels;
    UiRect clip;
    float contentHeight = 0.0F;
    float scroll = 0.0F;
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
    bool leftShift = false;
    bool rightShift = false;
    bool textStateDirty = false;

    void dirty(UiNodeId id);
    void erase(UiNodeId id);
    void emit(UiEventKind kind, const UiNodeRecord& node, UiValue value = {});
    void setFocus(UiNodeId id);
    struct Placement {
        UiNodeId id;
        UiRect logical;
        UiRect clip;
    };

    void visitLayout(UiNodeId id, UiRect logical, UiRect clip, bool rescale);
    void arrange(Placement entry, bool rescale, std::vector<Placement>& pending);
    static void placeList(UiNodeRecord& node, UiRect childClip, std::vector<Placement>& pending);
    void placeFlow(UiNodeRecord& node, UiRect childClip, std::vector<Placement>& pending);
    UiLayoutChild measure(const UiNodeRecord& node, float innerWidth) const;
    std::optional<TextLayout> shape(const UiNodeRecord& node, float widthPx) const;
    void refreshText(UiNodeRecord& node) const;
    UiNodeId hit(UiNodeId id, float x, float y) const;
    void focusables(UiNodeId id, std::vector<UiNodeId>& candidates) const;
    bool activate(UiNodeId id);
    bool navigate(UiNav direction);
    bool tab(bool backwards);
    bool key(const platform::KeyEvent& data);
    bool fieldKey(UiNodeRecord& node, UiTextField& field, const platform::KeyEvent& data);
    void fieldEdited(UiNodeRecord& node, const UiTextField& field);
    bool button(const platform::MouseButtonEvent& data);
    bool wheel(const platform::ScrollEvent& data);
    void slide(UiNodeRecord& node);
};

[[nodiscard]] bool uiContains(UiRect rect, float x, float y);
[[nodiscard]] bool uiFocusable(UiKind kind);

} // namespace kagami::render_2d
