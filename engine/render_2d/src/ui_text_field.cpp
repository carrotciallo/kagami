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

constexpr std::string_view kBullet = "\u2022";
constexpr std::size_t kUndoSteps = 100;

std::size_t characters(std::string_view text) {
    return text.size() - static_cast<std::size_t>(std::ranges::count_if(text, continuation));
}

struct ByteRange {
    std::uint32_t begin;
    std::uint32_t end;
};

std::uint32_t previousCharacter(std::string_view text, std::uint32_t at) {
    at -= std::min(at, 1U);
    while (at > 0 && continuation(text[at])) {
        --at;
    }
    return at;
}

std::uint32_t nextCharacter(std::string_view text, std::uint32_t at) {
    const auto size = static_cast<std::uint32_t>(text.size());
    at = std::min(at + 1, size);
    while (at < size && continuation(text[at])) {
        ++at;
    }
    return at;
}

/// The caret stops around `caret`.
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

/// `key`: an arrow, Home or End.
CaretStop moveCaret(const TextLayout& layout, TextCaret caret, platform::KeyCode key) {
    using platform::KeyCode;
    if (key == KeyCode::Home) {
        return layout.lines[caret.line].carets.front();
    }
    if (key == KeyCode::End) {
        return layout.lines[caret.line].carets.back();
    }
    if (key == KeyCode::Left || key == KeyCode::Right) {
        return horizontalCaret(layout, caret, key == KeyCode::Left);
    }
    if (key == KeyCode::Up && caret.line == 0) {
        return caret.stop;
    }
    const auto line = key == KeyCode::Up ? caret.line - 1 : caret.line + 1;
    if (line >= layout.lines.size()) {
        return caret.stop;
    }
    const auto& target = layout.lines[line];
    const float middle = target.baselineY + ((target.metrics.descent - target.metrics.ascent) / 2);
    return layout.hitTest(caret.stop.x, middle).stop;
}

} // namespace

UiTextField::UiTextField(std::string text, platform::TextInputPurpose purpose)
    : text_(std::move(text)), purpose_(purpose), caret_(static_cast<std::uint32_t>(text_.size())),
      anchor_(caret_) {}

void UiTextField::setText(std::string text) {
    text_ = std::move(text);
    caret_ = static_cast<std::uint32_t>(text_.size());
    anchor_ = caret_;
    affinity_ = CaretAffinity::Downstream;
    clearPreedit();
    undo_.clear();
    redo_.clear();
    step_ = Step::None;
}

std::uint32_t UiTextField::shownSize(std::string_view text) const {
    return static_cast<std::uint32_t>(purpose_ == platform::TextInputPurpose::Password
                                          ? characters(text) * kBullet.size()
                                          : text.size());
}

std::uint32_t UiTextField::toDisplay(std::uint32_t offset) const {
    const std::uint32_t shown = shownSize(std::string_view(text_).substr(0, offset));
    return offset <= caret_ ? shown : shown + shownSize(preedit_.utf8);
}

std::uint32_t UiTextField::fromDisplay(std::uint32_t offset) const {
    if (purpose_ != platform::TextInputPurpose::Password) {
        return offset;
    }
    std::uint32_t at = 0;
    for (std::size_t skip = offset / kBullet.size(); skip > 0; --skip) {
        ++at;
        while (at < text_.size() && continuation(text_[at])) {
            ++at;
        }
    }
    return at;
}

UiFieldDisplay UiTextField::display() const {
    UiFieldDisplay out{.preeditBegin = toDisplay(caret_),
                       .preeditEnd = toDisplay(caret_) + shownSize(preedit_.utf8)};
    if (purpose_ == platform::TextInputPurpose::Password) {
        for (std::size_t n = characters(text_) + characters(preedit_.utf8); n > 0; --n) {
            out.text += kBullet;
        }
        return out;
    }
    out.text = text_;
    out.text.insert(caret_, preedit_.utf8);
    return out;
}

void UiTextField::record(Step step) {
    if (step_ != step || caret_ != anchor_) {
        if (undo_.size() == kUndoSteps) {
            undo_.erase(undo_.begin());
        }
        undo_.push_back({.text = text_, .caret = caret_, .anchor = anchor_});
    }
    step_ = step;
    redo_.clear();
}

bool UiTextField::restore(std::vector<Snapshot>& from, std::vector<Snapshot>& to) {
    if (from.empty() || !preedit_.utf8.empty()) {
        return false;
    }
    to.push_back({.text = std::move(text_), .caret = caret_, .anchor = anchor_});
    text_ = std::move(from.back().text);
    caret_ = from.back().caret;
    anchor_ = from.back().anchor;
    from.pop_back();
    affinity_ = CaretAffinity::Downstream;
    step_ = Step::None;
    return true;
}

bool UiTextField::undo() {
    return restore(undo_, redo_);
}

bool UiTextField::redo() {
    return restore(redo_, undo_);
}

std::string UiTextField::selectedText() const {
    if (purpose_ == platform::TextInputPurpose::Password) {
        return {};
    }
    const std::uint32_t begin = std::min(caret_, anchor_);
    return text_.substr(begin, std::max(caret_, anchor_) - begin);
}

void UiTextField::paste(std::string_view text) {
    if (text.empty() || !preedit_.utf8.empty()) {
        return;
    }
    std::string line(text);
    std::ranges::replace_if(
        line, [](char byte) { return byte == '\n' || byte == '\r' || byte == '\t'; }, ' ');
    std::erase_if(
        line, [](char byte) { return static_cast<unsigned char>(byte) < 0x20 || byte == '\x7F'; });
    step_ = Step::None;
    insert(line);
    step_ = Step::None;
}

void UiTextField::insert(std::string_view text) {
    if (text.empty()) {
        return;
    }
    record(Step::Insert);
    eraseSelection();
    text_.insert(caret_, text);
    caret_ += static_cast<std::uint32_t>(text.size());
    anchor_ = caret_;
    affinity_ = CaretAffinity::Downstream;
}

void UiTextField::eraseSelection() {
    const std::uint32_t begin = std::min(caret_, anchor_);
    const std::uint32_t end = std::max(caret_, anchor_);
    if (begin == end) {
        return;
    }
    text_.erase(begin, end - begin);
    caret_ = begin;
    anchor_ = begin;
    affinity_ = CaretAffinity::Downstream;
}

void UiTextField::selectAll() {
    if (preedit_.utf8.empty()) {
        step_ = Step::None;
        anchor_ = 0;
        caret_ = static_cast<std::uint32_t>(text_.size());
        affinity_ = CaretAffinity::Downstream;
    }
}

void UiTextField::selectWord() {
    if (purpose_ == platform::TextInputPurpose::Password) {
        selectAll();
        return;
    }
    if (!preedit_.utf8.empty() || text_.empty()) {
        return;
    }
    enum class Kind : std::uint8_t { Letter, Space, Mark };
    const auto kind = [&](std::uint32_t at) {
        const auto byte = static_cast<unsigned char>(text_[at]);
        const bool letter = (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'z') ||
                            (byte >= 'A' && byte <= 'Z') || byte == '_' || byte >= 0x80;
        if (letter) {
            return Kind::Letter;
        }
        return byte == ' ' ? Kind::Space : Kind::Mark;
    };
    const auto size = static_cast<std::uint32_t>(text_.size());
    const std::uint32_t at = std::min(caret_, size - 1);
    anchor_ = at;
    caret_ = at;
    while (anchor_ > 0 && kind(anchor_ - 1) == kind(at)) {
        --anchor_;
    }
    while (caret_ < size && kind(caret_) == kind(at)) {
        ++caret_;
    }
    step_ = Step::None;
    affinity_ = CaretAffinity::Downstream;
}

std::pair<std::uint32_t, std::uint32_t> UiTextField::selection() const {
    return {toDisplay(std::min(caret_, anchor_)), toDisplay(std::max(caret_, anchor_))};
}

bool UiTextField::apply(const platform::TextInputEvent& event, const TextLayout& layout) {
    if (const auto* preedit = std::get_if<platform::Preedit>(&event.change)) {
        if (!preedit->utf8.empty() && caret_ != anchor_) {
            record(Step::Insert); // The commit continues it.
            eraseSelection();
        }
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
        while (begin < caret_ && !layout.caretAt(toDisplay(begin))) {
            ++begin;
        }
        while (end > caret_ && !layout.caretAt(toDisplay(end))) {
            --end;
        }
        if (begin != end) {
            record(Step::Insert); // An input method replaces text it has committed.
        }
        text_.erase(begin, end - begin);
        caret_ = begin;
        anchor_ = begin;
        affinity_ = CaretAffinity::Downstream;
    }
    return true;
}

bool UiTextField::apply(const platform::TextEvent& event, const TextLayout& /*layout*/) {
    if (preedit_.utf8.empty()) {
        const std::string_view utf8(event.utf8.data(), event.utf8.size());
        insert(utf8.substr(0, utf8.find('\0')));
    }
    return true;
}

void UiTextField::erase(bool forward, const TextLayout& layout) {
    if (!preedit_.utf8.empty()) {
        return;
    }
    if (caret_ != anchor_) {
        record(Step::Erase);
        eraseSelection();
        return;
    }
    auto range = ByteRange{previousCharacter(text_, caret_), nextCharacter(text_, caret_)};
    if (!layout.lines.empty()) {
        const auto shown = adjacent(layout, toDisplay(caret_), shownSize(text_));
        range = {fromDisplay(shown.begin), fromDisplay(shown.end)};
    }
    const auto begin = forward ? caret_ : range.begin;
    const auto end = forward ? range.end : caret_;
    if (begin == end) {
        return;
    }
    record(Step::Erase);
    text_.erase(begin, end - begin);
    caret_ = begin;
    anchor_ = begin;
    affinity_ = CaretAffinity::Downstream;
}

bool UiTextField::key(platform::KeyCode key, const TextLayout& layout, bool extend) {
    using platform::KeyCode;
    if (key == KeyCode::Backspace || key == KeyCode::Delete) {
        erase(key == KeyCode::Delete, layout);
        return true;
    }
    if (key != KeyCode::Left && key != KeyCode::Right && key != KeyCode::Up &&
        key != KeyCode::Down && key != KeyCode::Home && key != KeyCode::End) {
        return false;
    }
    if (!preedit_.utf8.empty()) {
        return true;
    }
    step_ = Step::None;
    if (!extend && caret_ != anchor_ && (key == KeyCode::Left || key == KeyCode::Right)) {
        caret_ = key == KeyCode::Left ? std::min(caret_, anchor_) : std::max(caret_, anchor_);
        anchor_ = caret_;
        affinity_ = CaretAffinity::Downstream;
        return true;
    }
    const auto caret = layout.caretAt(toDisplay(caret_), affinity_);
    if (!caret) {
        return true;
    }
    const auto next = moveCaret(layout, *caret, key);
    caret_ = fromDisplay(next.byteOffset);
    anchor_ = extend ? anchor_ : caret_;
    affinity_ = next.affinity;
    return true;
}

void UiTextField::placeCaret(const TextLayout& layout, float x, float y, bool extend) {
    if (!preedit_.utf8.empty()) {
        return; // The input method owns the caret until it commits.
    }
    step_ = Step::None;
    const auto caret = layout.hitTest(x, y);
    caret_ = fromDisplay(caret.stop.byteOffset);
    anchor_ = extend ? anchor_ : caret_;
    affinity_ = caret.stop.affinity;
}

void UiTextField::clearPreedit() {
    preedit_ = {};
}

bool UiTextField::caretVisible() const {
    return preedit_.utf8.empty() || preedit_.cursorEnd >= 0;
}

platform::TextInputRect UiTextField::caretRect(const TextLayout& layout, float originX,
                                               float originY) const {
    platform::TextInputRect cursor{.x = static_cast<std::int32_t>(std::lround(originX)),
                                   .y = static_cast<std::int32_t>(std::lround(originY)),
                                   .width = 1,
                                   .height = 1};
    const auto inPreedit =
        std::min(static_cast<std::size_t>(std::max(preedit_.cursorEnd, 0)), preedit_.utf8.size());
    const std::uint32_t begin = toDisplay(caret_);
    auto caret = layout.caretAt(
        begin + shownSize(std::string_view(preedit_.utf8).substr(0, inPreedit)), affinity_);
    if (!caret) {
        caret = layout.caretAt(begin, affinity_); // The cursor is inside a grapheme.
    }
    if (caret) {
        const auto& line = layout.lines[caret->line];
        cursor.x = static_cast<std::int32_t>(std::lround(originX + caret->stop.x));
        cursor.y =
            static_cast<std::int32_t>(std::lround(originY + line.baselineY - line.metrics.ascent));
        cursor.height = std::max(
            1, static_cast<std::int32_t>(std::lround(line.metrics.ascent + line.metrics.descent)));
    }
    return cursor;
}

platform::TextInputState UiTextField::state(const TextLayout& layout, float originX,
                                            float originY) const {
    // Never expose a password to the platform's surrounding-text service.
    const bool password = purpose_ == platform::TextInputPurpose::Password;
    return {.enabled = true,
            .cursorRect = caretRect(layout, originX, originY),
            .purpose = purpose_,
            .surroundingText = password ? std::string{} : text_,
            .caret = password ? 0U : caret_};
}

} // namespace kagami::render_2d
