// SPDX-License-Identifier: Apache-2.0
#pragma once

// The fonts of an application's UI (docs/gameplay.md §9).

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/render_2d/text.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {

class AssetLibrary;

/// What a `.fontset.json` file says. A character takes the first font of a chain that has it.
struct FontSet {
    struct Face {
        std::string name; ///< What `font` of a UI node refers to.
        Guid font;
    };
    using Chain = std::vector<std::uint32_t>; ///< Indices in `faces`.
    struct Locale {
        std::string name;
        Chain chain;
    };
    std::vector<Face> faces;
    Chain fallback; ///< For every locale that has no chain of its own.
    std::vector<Locale> locales;
};

inline constexpr std::size_t kMaxFontFaces = 64;

[[nodiscard]] Result<void> validateFontSet(const FontSet& set);
[[nodiscard]] std::vector<std::byte> writeFontSet(const FontSet& set);
[[nodiscard]] Result<FontSet> readFontSet(std::span<const std::byte> bytes);

/// The loaded fonts of a font set. The documents that use them and their glyph atlas share one,
/// which outlives them all in one place.
class UiFonts {
public:
    /// Without fonts, no text shows.
    UiFonts() = default;
    [[nodiscard]] static Result<UiFonts> load(const AssetLibrary& assets, const Guid& set);

    [[nodiscard]] const render_2d::FontLibrary& library() const noexcept { return library_; }
    [[nodiscard]] std::span<const render_2d::FontId> chain(std::string_view locale) const;
    [[nodiscard]] std::optional<render_2d::FontId> face(std::string_view name) const;

private:
    struct Named {
        std::string name;
        std::vector<render_2d::FontId> fonts; ///< One for a face, the chain for a locale.
    };
    render_2d::FontLibrary library_;
    std::vector<Named> faces_;
    std::vector<Named> locales_;
    std::vector<render_2d::FontId> fallback_;
};

} // namespace kagami::runtime
