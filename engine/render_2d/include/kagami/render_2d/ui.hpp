// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/handle.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/render_2d/ui_layout.hpp>
#include <kagami/render_2d/ui_text_field.hpp>

#include <array>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace kagami::render_2d {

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

struct UiNodeDesc {
    UiKind kind = UiKind::Box;
    std::string id;
    UiStyle style;
    float width = 0.0F; ///< Preferred logical width; zero lets layout measure text.
    float height = 0.0F;
    std::string text;
    std::vector<UiTextRun> textRuns;
    TextAlign textAlign = TextAlign::Start;
    platform::TextInputPurpose purpose = platform::TextInputPurpose::Normal;
    float value = 0.0F;      ///< Toggle 0/1, slider normalized to [0,1].
    float rowHeight = 24.0F; ///< Logical height of fixed list rows.
};

enum class UiEventKind : std::uint8_t { Activate, ValueChanged, FocusChanged, Submit };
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
    bool setStyle(UiNodeId id, const UiStyle& style);
    bool setText(UiNodeId id, std::string text);
    bool setValue(UiNodeId id, float value);
    bool setScroll(UiNodeId id, float logicalOffset);
    bool setNeighbor(UiNodeId id, UiNav direction, UiNodeId neighbor);

    /// Width, height and all exposed rectangles are framebuffer pixels.
    void layout(platform::ResizeEvent viewport);
    [[nodiscard]] std::optional<UiRect> rect(UiNodeId id) const;
    [[nodiscard]] UiNodeId hitTest(float x, float y) const;
    [[nodiscard]] const TextLayout* textLayout(UiNodeId id) const;
    [[nodiscard]] const platform::Preedit* preedit(UiNodeId id) const;
    [[nodiscard]] UiNodeId focused() const;
    [[nodiscard]] UiNodeId hovered() const;
    [[nodiscard]] UiNodeId captured() const;
    [[nodiscard]] std::size_t lastLayoutVisits() const;

    /// True if gameplay must not receive this event. Gamepad commands are press edges.
    bool route(const platform::WindowEventPayload& event);
    bool gamepad(platform::GamepadButton button);
    [[nodiscard]] std::vector<UiEvent> takeEvents();
    /// When present, pass the state to Window::setTextInput; layout/route never call the window.
    [[nodiscard]] std::optional<platform::TextInputState> takeTextInputState();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::render_2d
