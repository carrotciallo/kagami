// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/window.hpp>
#include <kagami/render_2d/text.hpp>

#include <string>
#include <string_view>

namespace kagami::render_2d {

/// Headless single-field editor. Layout coordinates and the IME rectangle use framebuffer pixels.
class UiTextField {
public:
    explicit UiTextField(std::string text = {},
                         platform::TextInputPurpose purpose = platform::TextInputPurpose::Normal);

    [[nodiscard]] const std::string& text() const { return text_; }
    [[nodiscard]] const platform::Preedit& preedit() const { return preedit_; }
    void setText(std::string text);
    bool apply(const platform::TextInputEvent& event, const TextLayout& layout);
    bool apply(const platform::TextEvent& event, const TextLayout& layout);
    bool key(platform::KeyCode key, const TextLayout& layout);
    void placeCaret(const TextLayout& layout, float x, float y);
    void clearPreedit();
    [[nodiscard]] platform::TextInputState state(const TextLayout& layout, float originX,
                                                 float originY) const;

private:
    void insert(std::string_view text);
    std::string text_;
    platform::TextInputPurpose purpose_;
    platform::Preedit preedit_;
    std::uint32_t caret_ = 0;
    CaretAffinity affinity_ = CaretAffinity::Downstream;
};

} // namespace kagami::render_2d
