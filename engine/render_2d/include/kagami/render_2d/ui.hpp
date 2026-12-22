// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/handle.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/render_2d/ui_layout.hpp>
#include <kagami/render_2d/ui_text_field.hpp>
#include <kagami/rhi/types.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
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
};

/// Textures of the image nodes by UiNodeDesc::image, as QuadBatcher::image() takes them.
using UiImages = std::map<std::string, rhi::TextureHandle, std::less<>>;

struct UiNodeDesc {
    UiKind kind = UiKind::Box;
    std::string id;
    UiStyle style;
    float width = 0.0F; ///< Preferred logical width; zero lets layout measure text.
    float height = 0.0F;
    std::string text;    ///< Of text nodes, text fields and buttons.
    TextStyle textStyle; ///< Outside textRuns, which text fields ignore.
    std::vector<UiTextRun> textRuns;
    TextAlign textAlign = TextAlign::Start; ///< Button labels are always centered.
    UiPaint paint;
    std::string image; ///< Key in UiImages.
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
    /// Every node in document order, parents before their children.
    [[nodiscard]] std::vector<UiNodeId> nodes() const;
    [[nodiscard]] UiNodeId parent(UiNodeId id) const;
    bool setStyle(UiNodeId id, const UiStyle& style);
    bool setText(UiNodeId id, std::string text);
    bool setValue(UiNodeId id, float value);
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
    [[nodiscard]] std::size_t lastLayoutVisits() const;

    /// Adds the tree's quads to `batcher` in paint order, from the last layout(). An image missing
    /// from `images` shows as magenta.
    void draw(QuadBatcher& batcher, const UiImages& images = {}) const;

    /// True if gameplay must not receive this event. Gamepad commands are press edges.
    bool route(const platform::WindowEventPayload& event);
    bool gamepad(platform::GamepadButton button);
    /// Focuses a visible button, toggle or text field and presses it, as gamepad South would.
    [[nodiscard]] Result<void> activate(UiNodeId id);
    [[nodiscard]] std::vector<UiEvent> takeEvents();
    /// When present, pass the state to Window::setTextInput; layout/route never call the window.
    [[nodiscard]] std::optional<platform::TextInputState> takeTextInputState();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::render_2d
