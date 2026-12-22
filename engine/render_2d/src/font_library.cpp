// SPDX-License-Identifier: Apache-2.0

#include "font_library.hpp"

#include <kagami/core/assert.hpp>

#include <utility>

namespace kagami::render_2d {

const LoadedFont& FontLibrary::Impl::font(FontId id) const {
    const auto index = static_cast<std::size_t>(id);
    KAGAMI_ASSERT(index < fonts.size(), "FontId from another FontLibrary");
    return fonts[index];
}

FontLibrary::FontLibrary() : impl_(std::make_unique<Impl>()) {}
FontLibrary::~FontLibrary() = default;
FontLibrary::FontLibrary(FontLibrary&&) noexcept = default;
FontLibrary& FontLibrary::operator=(FontLibrary&&) noexcept = default;

Result<FontId> FontLibrary::addFont(std::span<const std::byte> data) {
    LoadedFont loaded;
    loaded.data.assign(data.begin(), data.end());
    // HarfBuzz reads the bytes in place; the vector outlives the blob (members are destroyed in
    // reverse order).
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): a byte view of the same buffer.
    const auto* bytes = reinterpret_cast<const char*>(loaded.data.data());
    loaded.blob.reset(hb_blob_create(bytes, static_cast<unsigned int>(loaded.data.size()),
                                     HB_MEMORY_MODE_READONLY, nullptr, nullptr));
    loaded.face.reset(hb_face_create(loaded.blob.get(), 0));
    if (hb_face_get_glyph_count(loaded.face.get()) == 0) {
        return makeError(ErrorCode::InvalidArgument, "not an OpenType or TrueType font");
    }
    loaded.unitsPerEm = hb_face_get_upem(loaded.face.get());
    loaded.font.reset(hb_font_create(loaded.face.get()));
    const auto upem = static_cast<int>(loaded.unitsPerEm);
    hb_font_set_scale(loaded.font.get(), upem, upem);
    hb_font_make_immutable(loaded.font.get()); // Shared by the glyph jobs.
    impl_->fonts.push_back(std::move(loaded));
    return static_cast<FontId>(impl_->fonts.size() - 1);
}

std::uint32_t FontLibrary::unitsPerEm(FontId font) const {
    return impl_->font(font).unitsPerEm;
}

bool FontLibrary::hasGlyph(FontId font, char32_t codepoint) const {
    hb_codepoint_t glyph = 0;
    return hb_font_get_nominal_glyph(impl_->font(font).font.get(), codepoint, &glyph) != 0 &&
           glyph != 0;
}

LineMetrics FontLibrary::metrics(FontId font, float pixelSize) const {
    const LoadedFont& loaded = impl_->font(font);
    hb_font_extents_t extents{};
    hb_font_get_h_extents(loaded.font.get(), &extents);
    const float scale = pixelSize / static_cast<float>(loaded.unitsPerEm);
    return LineMetrics{.ascent = static_cast<float>(extents.ascender) * scale,
                       .descent = static_cast<float>(-extents.descender) * scale,
                       .lineGap = static_cast<float>(extents.line_gap) * scale};
}

} // namespace kagami::render_2d
