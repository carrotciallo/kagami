// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/window.hpp>
#include <kagami/render_2d/text.hpp>

#include <string>
#include <string_view>
#include <utility>

namespace kagami::render_2d {

/// What a text field shows: the committed text with the preedit at the caret. A password shows one
/// bullet per character instead.
struct UiFieldDisplay {
    std::string text;
    std::uint32_t preeditBegin = 0; ///< Byte range of the preedit in `text`.
    std::uint32_t preeditEnd = 0;
};

/// Headless single-field editor. Layout coordinates and the IME rectangle use framebuffer pixels.
/// Every `layout` parameter is the paragraph of display().text.
class UiTextField {
public:
    explicit UiTextField(std::string text = {},
                         platform::TextInputPurpose purpose = platform::TextInputPurpose::Normal);

    [[nodiscard]] const std::string& text() const { return text_; }
    [[nodiscard]] const platform::Preedit& preedit() const { return preedit_; }
    [[nodiscard]] UiFieldDisplay display() const;
    void setText(std::string text);
    bool apply(const platform::TextInputEvent& event, const TextLayout& layout);
    bool apply(const platform::TextEvent& event, const TextLayout& layout);
    /// `extend` keeps the other end of the selection when the caret moves.
    bool key(platform::KeyCode key, const TextLayout& layout, bool extend = false);
    void placeCaret(const TextLayout& layout, float x, float y, bool extend = false);
    void selectAll();
    /// Bytes [first, second) of the display; equal without a selection.
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> selection() const;
    void clearPreedit();
    /// The caret, or the preedit's own cursor, with the layout's top-left corner at the origin.
    [[nodiscard]] platform::TextInputRect caretRect(const TextLayout& layout, float originX,
                                                    float originY) const;
    /// False while the input method hides the cursor.
    [[nodiscard]] bool caretVisible() const;
    [[nodiscard]] platform::TextInputState state(const TextLayout& layout, float originX,
                                                 float originY) const;

private:
    void insert(std::string_view text); ///< In place of the selection.
    bool eraseSelection();
    /// Bytes that `text` takes in the display.
    [[nodiscard]] std::uint32_t shownSize(std::string_view text) const;
    /// Byte offset in text_ to one in the display, and back while there is no preedit.
    [[nodiscard]] std::uint32_t toDisplay(std::uint32_t offset) const;
    [[nodiscard]] std::uint32_t fromDisplay(std::uint32_t offset) const;
    std::string text_;
    platform::TextInputPurpose purpose_;
    platform::Preedit preedit_;
    std::uint32_t caret_ = 0;
    std::uint32_t anchor_ = 0; ///< The other end of the selection.
    CaretAffinity affinity_ = CaretAffinity::Downstream;
};

} // namespace kagami::render_2d
