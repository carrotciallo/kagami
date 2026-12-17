// SPDX-License-Identifier: Apache-2.0
#include <kagami/render_2d/ui_text_field.hpp>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <ranges>
#include <utility>

namespace kagami::render_2d {
namespace {

bool continuation(char byte) {
    return (static_cast<unsigned char>(byte) & 0xC0U) == 0x80U;
}

struct ByteRange {
    std::uint32_t begin;
    std::uint32_t end;
};

ByteRange adjacent(const TextLayout& layout, std::uint32_t caret, std::uint32_t length) {
    ByteRange range{0, length};
    for (const auto& line : layout.lines) {
        for (const auto stop : line.carets) {
            if (stop.byteOffset < caret) {
                range.begin = std::max(range.begin, stop.byteOffset);
            }
            if (stop.byteOffset > caret) {
                range.end = std::min(range.end, stop.byteOffset);
            }
        }
    }
    return range;
}

CaretStop horizontalCaret(const TextLayout& layout, TextCaret caret, bool left) {
    const auto& stops = layout.lines[caret.line].carets;
    const auto samePosition = [&](CaretStop stop) {
        return stop.byteOffset == caret.stop.byteOffset && stop.x == caret.stop.x;
    };
    const auto current = std::ranges::find_if(stops, [&](CaretStop stop) {
        return samePosition(stop) && stop.affinity == caret.stop.affinity;
    });
    // Adjacent glyph clusters often emit coincident upstream/downstream stops for one byte.
    if (left) {
        const auto start = std::make_reverse_iterator(current);
        const auto other = std::find_if_not(start, stops.rend(), samePosition);
        if (other != stops.rend()) {
            return *other;
        }
        return caret.line > 0 ? layout.lines[caret.line - 1].carets.back() : caret.stop;
    }

    const auto other = std::find_if_not(std::next(current), stops.end(), samePosition);
    if (other != stops.end()) {
        return *other;
    }
    return caret.line + 1 < layout.lines.size() ? layout.lines[caret.line + 1].carets.front()
                                                : caret.stop;
}

CaretStop moveCaret(const TextLayout& layout, TextCaret caret, platform::KeyCode key) {
    using platform::KeyCode;
    switch (key) {
    case KeyCode::Home:
        return layout.lines[caret.line].carets.front();
    case KeyCode::End:
        return layout.lines[caret.line].carets.back();
    case KeyCode::Left:
    case KeyCode::Right:
        return horizontalCaret(layout, caret, key == KeyCode::Left);
    case KeyCode::Up:
    case KeyCode::Down: {
        if (key == KeyCode::Up && caret.line == 0) {
            return caret.stop;
        }
        const auto line = key == KeyCode::Up ? caret.line - 1 : caret.line + 1;
        if (line >= layout.lines.size()) {
            return caret.stop;
        }
        const auto& target = layout.lines[line];
        const float middle =
            target.baselineY + ((target.metrics.descent - target.metrics.ascent) / 2);
        return layout.hitTest(caret.stop.x, middle).stop;
    }
    default:
        return caret.stop;
    }
}

} // namespace

UiTextField::UiTextField(std::string text, platform::TextInputPurpose purpose)
    : text_(std::move(text)), purpose_(purpose), caret_(static_cast<std::uint32_t>(text_.size())) {}

void UiTextField::setText(std::string text) {
    text_ = std::move(text);
    caret_ = static_cast<std::uint32_t>(text_.size());
    affinity_ = CaretAffinity::Downstream;
    clearPreedit();
}

void UiTextField::insert(std::string_view text) {
    text_.insert(caret_, text);
    caret_ += static_cast<std::uint32_t>(text.size());
    affinity_ = CaretAffinity::Downstream;
}

bool UiTextField::apply(const platform::TextInputEvent& event, const TextLayout& layout) {
    if (const auto* preedit = std::get_if<platform::Preedit>(&event.change)) {
        preedit_ = *preedit;
    } else if (const auto* commit = std::get_if<platform::Commit>(&event.change)) {
        insert(commit->utf8);
        clearPreedit();
    } else {
        const auto deletion = std::get<platform::DeleteSurrounding>(event.change);
        const auto length = static_cast<std::uint32_t>(text_.size());
        auto begin = caret_ - std::min(caret_, deletion.beforeBytes);
        auto end = caret_ + std::min(length - caret_, deletion.afterBytes);
        // Protocol offsets are bytes. Round inward rather than delete an unrequested character.
        while (begin < caret_ && continuation(text_[begin])) {
            ++begin;
        }
        while (end < length && end > caret_ && continuation(text_[end])) {
            --end;
        }
        // A byte-aligned request can still land inside a grapheme (e.g. before a combining mark).
        while (begin < caret_ && !layout.caretAt(begin)) {
            ++begin;
        }
        while (end > caret_ && !layout.caretAt(end)) {
            --end;
        }
        text_.erase(begin, end - begin);
        caret_ = begin;
        affinity_ = CaretAffinity::Downstream;
    }
    return true;
}

bool UiTextField::apply(const platform::TextEvent& event, const TextLayout& /*layout*/) {
    if (preedit_.utf8.empty()) {
        const auto* const end = std::ranges::find(event.utf8, '\0');
        insert(std::string_view(event.utf8.data(),
                                static_cast<std::size_t>(end - event.utf8.begin())));
    }
    return true;
}

bool UiTextField::key(platform::KeyCode key, const TextLayout& layout) {
    using platform::KeyCode;
    if (key == KeyCode::Backspace || key == KeyCode::Delete) {
        if (preedit_.utf8.empty()) {
            const auto range = adjacent(layout, caret_, static_cast<std::uint32_t>(text_.size()));
            const auto begin = key == KeyCode::Backspace ? range.begin : caret_;
            const auto end = key == KeyCode::Delete ? range.end : caret_;
            text_.erase(begin, end - begin);
            caret_ = begin;
            affinity_ = CaretAffinity::Downstream;
        }
        return true;
    }

    if (key != KeyCode::Left && key != KeyCode::Right && key != KeyCode::Up &&
        key != KeyCode::Down && key != KeyCode::Home && key != KeyCode::End) {
        return false;
    }
    if (!preedit_.utf8.empty()) {
        return true;
    }
    const auto caret = layout.caretAt(caret_, affinity_);
    if (!caret) {
        return true;
    }
    const auto next = moveCaret(layout, *caret, key);
    caret_ = next.byteOffset;
    affinity_ = next.affinity;
    return true;
}

void UiTextField::placeCaret(const TextLayout& layout, float x, float y) {
    const auto caret = layout.hitTest(x, y);
    caret_ = caret.stop.byteOffset;
    affinity_ = caret.stop.affinity;
}

void UiTextField::clearPreedit() {
    preedit_ = {};
}

platform::TextInputState UiTextField::state(const TextLayout& layout, float originX,
                                            float originY) const {
    platform::TextInputRect cursor{.x = static_cast<std::int32_t>(std::lround(originX)),
                                   .y = static_cast<std::int32_t>(std::lround(originY)),
                                   .width = 1,
                                   .height = 1};
    if (const auto caret = layout.caretAt(caret_, affinity_)) {
        const auto& line = layout.lines[caret->line];
        cursor.x = static_cast<std::int32_t>(std::lround(originX + caret->stop.x));
        cursor.y =
            static_cast<std::int32_t>(std::lround(originY + line.baselineY - line.metrics.ascent));
        cursor.height = std::max(
            1, static_cast<std::int32_t>(std::lround(line.metrics.ascent + line.metrics.descent)));
    }
    // Never expose a password to the platform's surrounding-text service.
    const bool password = purpose_ == platform::TextInputPurpose::Password;
    return {.enabled = true,
            .cursorRect = cursor,
            .purpose = purpose_,
            .surroundingText = password ? std::string{} : text_,
            .caret = password ? 0U : caret_};
}

} // namespace kagami::render_2d
