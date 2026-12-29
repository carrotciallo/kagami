// SPDX-License-Identifier: Apache-2.0
#pragma once

// A JSON source with a history (RFC 0006 §3.3): edits name a place in it and leave the bytes of
// everything else alone, so a file that was not changed is saved as it was opened.

#include "scene_document.hpp"

#include <kagami/core/error.hpp>

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

/// A place in a document as a JSON pointer: "/states/3/clip", and "" for all of it. A '/' in the
/// name of a member is "~1" and a '~' is "~0".
namespace json_place {

/// Of a member or an element below `parent`.
[[nodiscard]] std::string within(std::string_view parent, std::string_view name);
[[nodiscard]] std::string within(std::string_view parent, std::size_t index);
/// "/states" of "/states/3".
[[nodiscard]] std::string_view parentOf(std::string_view place);
/// The name of a member, as text, or the number of an element.
[[nodiscard]] std::string nameOf(std::string_view place);

} // namespace json_place

/// Of valid JSON without spaces around it. None if nothing is there.
[[nodiscard]] std::optional<std::string> jsonAt(std::string_view text, std::string_view place);
/// The names of the members as text, or the numbers of the elements; none of other values.
[[nodiscard]] std::vector<std::string> namesIn(std::string_view json);

// Each returns the whole text after a change; `text` may have spaces around it. A place that is
// not there fails, but for the last member and the objects above it in withValue().

[[nodiscard]] Result<std::string> withValue(const std::string& text, std::string_view place,
                                            const std::string& value);
[[nodiscard]] Result<std::string> without(const std::string& text, std::string_view place);
/// Puts an element before number `index` of a list, or at its end. Makes the list if need be.
[[nodiscard]] Result<std::string> withElement(const std::string& text, std::string_view list,
                                              std::size_t index, const std::string& value);
/// Puts element `from` of a list where `to` is.
[[nodiscard]] Result<std::string> withMoved(const std::string& text, std::string_view list,
                                            std::size_t from, std::size_t to);
/// Gives a member another name. Fails if there is one with it.
[[nodiscard]] Result<std::string> withName(const std::string& text, std::string_view place,
                                           std::string_view name);

class JsonDocument {
public:
    /// Says what is wrong with a text, so that the engine would not take it.
    using Check = std::function<Result<void>(const std::string&)>;

    /// Fails unless `text` is a JSON object. It need not pass the check.
    [[nodiscard]] static Result<JsonDocument> open(std::string text, Check check);

    [[nodiscard]] const std::string& text() const { return states_[at_].text; }
    /// Of text() by the check; empty if there is nothing wrong.
    [[nodiscard]] const std::string& problem() const { return problem_; }

    /// `text` comes from the functions above.
    void change(const EditInfo& info, std::string text);
    [[nodiscard]] bool canUndo() const { return at_ != 0; }
    [[nodiscard]] bool canRedo() const { return at_ + 1 != states_.size(); }
    void undo();
    void redo();

    [[nodiscard]] bool modified() const { return text() != saved_; }
    void setSaved() { saved_ = text(); }
    /// As it was opened or saved last.
    [[nodiscard]] const std::string& savedText() const { return saved_; }

private:
    struct State {
        std::string text;
        EditInfo made; ///< What made it of the state before.
    };
    JsonDocument(std::string text, Check check);
    void examine();

    Check check_;
    std::vector<State> states_;
    std::size_t at_ = 0;
    std::string saved_;
    std::string problem_;
};

} // namespace kagami::editor
