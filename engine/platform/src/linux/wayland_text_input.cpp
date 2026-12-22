// SPDX-License-Identifier: Apache-2.0
#include "linux/wayland_helpers.hpp"

#include <text-input-unstable-v3-client-protocol.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace kagami::platform::detail {
namespace {

constexpr std::size_t kSurroundingLimit = 4000;

bool atBoundary(std::string_view text, std::size_t offset) {
    return offset == text.size() || (static_cast<unsigned char>(text[offset]) & 0xC0U) != 0x80U;
}

std::size_t boundaryBefore(std::string_view text, std::size_t offset) {
    while (offset > 0 && !atBoundary(text, offset)) {
        --offset;
    }
    return offset;
}

std::size_t boundaryAfter(std::string_view text, std::size_t offset) {
    while (!atBoundary(text, offset)) {
        ++offset;
    }
    return offset;
}

std::size_t caretByte(const TextInputState& state) {
    return boundaryBefore(state.surroundingText,
                          std::min<std::size_t>(state.caret, state.surroundingText.size()));
}

std::uint32_t contentHint(TextInputPurpose purpose) {
    return purpose == TextInputPurpose::Password ? ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT |
                                                       ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA
                                                 : ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE;
}

std::uint32_t contentPurpose(TextInputPurpose purpose) {
    switch (purpose) {
    case TextInputPurpose::Normal:
        return ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;
    case TextInputPurpose::Password:
        return ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD;
    case TextInputPurpose::Number:
        return ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NUMBER;
    }
    return ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;
}

} // namespace

void WaylandWindow::createTextInput() {
    if (seat_ == nullptr || textInputManager_ == nullptr) {
        return;
    }
    textInput_ = zwp_text_input_manager_v3_get_text_input(textInputManager_, seat_);
    static constexpr zwp_text_input_v3_listener kListener{
        .enter =
            [](void* data, zwp_text_input_v3*, wl_surface* surface) {
                auto* window = self(data);
                window->textInputEntered_ = surface == window->surface_;
                window->syncTextInput();
            },
        .leave =
            [](void* data, zwp_text_input_v3*, wl_surface*) {
                auto* window = self(data);
                window->textInputEntered_ = false;
                window->syncTextInput();
            },
        .preedit_string =
            [](void* data, zwp_text_input_v3*, const char* text, std::int32_t begin,
               std::int32_t end) {
                self(data)->textInputBatch_.preedit =
                    text != nullptr ? Preedit{text, begin, end} : Preedit{};
            },
        .commit_string =
            [](void* data, zwp_text_input_v3*, const char* text) {
                if (text != nullptr) {
                    self(data)->textInputBatch_.commit = Commit{text};
                } else {
                    self(data)->textInputBatch_.commit.reset();
                }
            },
        .delete_surrounding_text =
            [](void* data, zwp_text_input_v3*, std::uint32_t before, std::uint32_t after) {
                self(data)->textInputBatch_.deletion = DeleteSurrounding{before, after};
            },
        .done = [](void* data, zwp_text_input_v3*,
                   std::uint32_t serial) { self(data)->onTextInputDone(serial); },
    };
    zwp_text_input_v3_add_listener(textInput_, &kListener, this);
}

void WaylandWindow::destroyTextInput() noexcept {
    destroyIf(textInput_, zwp_text_input_v3_destroy);
    destroyIf(textInputManager_, zwp_text_input_manager_v3_destroy);
}

void WaylandWindow::setTextInput(const TextInputState& state) {
    // An unchanged commit could make an input method answer with a `done` whose event leads here
    // again.
    if (state == textInputState_) {
        return;
    }
    textInputState_ = state;
    textInputDirty_ = true;
    syncTextInput();
}

void WaylandWindow::syncTextInput() {
    if (textInput_ == nullptr) {
        return;
    }
    const bool enable = textInputEntered_ && textInputState_.enabled;
    if (!enable) {
        if (textInputActive_) {
            zwp_text_input_v3_disable(textInput_);
            zwp_text_input_v3_commit(textInput_);
            ++textInputSerial_;
            textInputActive_ = false;
            textInputBlocked_ = false;
            textInputBatch_ = {};
            if (std::exchange(textInputHasPreedit_, false)) {
                push(TextInputEvent{Preedit{}});
            }
        }
        return;
    }
    if (textInputBlocked_ || (textInputActive_ && !textInputDirty_)) {
        return;
    }
    if (!textInputActive_) {
        zwp_text_input_v3_enable(textInput_);
        textInputActive_ = true;
    }

    const auto& state = textInputState_;
    if (state.purpose == TextInputPurpose::Password) {
        zwp_text_input_v3_set_surrounding_text(textInput_, "", 0, 0);
    } else {
        const std::string_view text = state.surroundingText;
        const std::size_t caret = caretByte(state);
        const std::size_t windowStart =
            std::min(caret - std::min(caret, kSurroundingLimit / 2),
                     text.size() - std::min(text.size(), kSurroundingLimit));
        const std::size_t begin = boundaryAfter(text, windowStart);
        const std::size_t end =
            boundaryBefore(text, begin + std::min(text.size() - begin, kSurroundingLimit));
        const std::string surrounding(text.substr(begin, end - begin));
        const auto relative = static_cast<std::int32_t>(caret - begin);
        zwp_text_input_v3_set_surrounding_text(textInput_, surrounding.c_str(), relative, relative);
    }
    zwp_text_input_v3_set_content_type(textInput_, contentHint(state.purpose),
                                       contentPurpose(state.purpose));
    const auto logical = [this](std::int32_t value) {
        return static_cast<std::int32_t>(std::lround(static_cast<double>(value) / scale_));
    };
    const auto& rect = state.cursorRect;
    zwp_text_input_v3_set_cursor_rectangle(textInput_, logical(rect.x), logical(rect.y),
                                           logical(rect.width), logical(rect.height));
    zwp_text_input_v3_commit(textInput_);
    ++textInputSerial_;
    textInputDirty_ = false;
}

void WaylandWindow::onTextInputDone(std::uint32_t serial) {
    auto batch = std::exchange(textInputBatch_, {});
    if (!textInputActive_) {
        return;
    }
    textInputBlocked_ = serial != textInputSerial_;
    if (batch.deletion && textInputState_.purpose != TextInputPurpose::Password) {
        const std::string_view text = textInputState_.surroundingText;
        const std::size_t caret = caretByte(textInputState_);
        const std::size_t begin =
            boundaryAfter(text, caret - std::min<std::size_t>(batch.deletion->beforeBytes, caret));
        const std::size_t end = boundaryBefore(
            text, caret + std::min<std::size_t>(batch.deletion->afterBytes, text.size() - caret));
        push(TextInputEvent{DeleteSurrounding{static_cast<std::uint32_t>(caret - begin),
                                              static_cast<std::uint32_t>(end - caret)}});
    }
    if (batch.commit) {
        push(TextInputEvent{std::move(*batch.commit)});
    }
    const bool hasPreedit = !batch.preedit.utf8.empty();
    if (std::exchange(textInputHasPreedit_, hasPreedit) || hasPreedit) {
        push(TextInputEvent{std::move(batch.preedit)});
    }
    syncTextInput();
}

} // namespace kagami::platform::detail
