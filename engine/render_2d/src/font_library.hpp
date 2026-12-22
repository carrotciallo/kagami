// SPDX-License-Identifier: Apache-2.0
// FontLibrary internals shared by the render_2d sources: the HarfBuzz objects of each font.

#pragma once

#include <kagami/render_2d/text.hpp>

#include <hb.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace kagami::render_2d {

struct HbBlobDeleter {
    void operator()(hb_blob_t* blob) const noexcept { hb_blob_destroy(blob); }
};
struct HbFaceDeleter {
    void operator()(hb_face_t* face) const noexcept { hb_face_destroy(face); }
};
struct HbFontDeleter {
    void operator()(hb_font_t* font) const noexcept { hb_font_destroy(font); }
};

struct LoadedFont {
    std::vector<std::byte> data; ///< Owns the bytes `blob` points into.
    std::unique_ptr<hb_blob_t, HbBlobDeleter> blob;
    std::unique_ptr<hb_face_t, HbFaceDeleter> face;
    std::unique_ptr<hb_font_t, HbFontDeleter>
        font; ///< Scaled to units per em: positions in font units.
    std::uint32_t unitsPerEm = 0;
};

struct FontLibrary::Impl {
    /// A deque, so glyph jobs keep their font while another one is added.
    std::deque<LoadedFont> fonts;

    [[nodiscard]] const LoadedFont& font(FontId id) const;
};

} // namespace kagami::render_2d
