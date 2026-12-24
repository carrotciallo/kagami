// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/ui_fonts.hpp>

#include <algorithm>
#include <format>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kMagic = 0x544E464B; // "KFNT"
constexpr std::uint32_t kVersion = 1;

/// Whether names of 1 to 63 bytes appear once each.
template <typename T>
[[nodiscard]] bool validNames(const std::vector<T>& items) {
    return std::ranges::all_of(items, [&items](const T& item) {
        return !item.name.empty() && item.name.size() < 64 &&
               std::ranges::count(items, item.name, &T::name) == 1;
    });
}

void writeChain(BinaryWriter& out, const FontSet::Chain& chain) {
    out.u32(static_cast<std::uint32_t>(chain.size()));
    for (const std::uint32_t face : chain) {
        out.u32(face);
    }
}

void readChain(BinaryReader& in, FontSet::Chain& chain) {
    const std::uint32_t count = in.u32();
    for (std::uint32_t i = 0; in.ok() && i < count; ++i) {
        chain.push_back(in.u32());
    }
}

} // namespace

Result<void> validateFontSet(const FontSet& set) {
    if (set.faces.empty() || set.faces.size() > kMaxFontFaces || !validNames(set.faces) ||
        std::ranges::any_of(set.faces, [](const auto& face) { return face.font.isNull(); })) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a font set has 1 to {} faces, each with a font and a name "
                                     "of its own of 1 to 63 bytes",
                                     kMaxFontFaces));
    }
    const auto valid = [&set](const FontSet::Chain& chain) {
        return !chain.empty() && std::ranges::all_of(chain, [&](std::uint32_t face) {
            return face < set.faces.size() && std::ranges::count(chain, face) == 1;
        });
    };
    if (!valid(set.fallback) || !validNames(set.locales) ||
        !std::ranges::all_of(set.locales, valid, &FontSet::Locale::chain)) {
        return makeError(ErrorCode::InvalidArgument,
                         "a font set has a fallback chain and at most one per locale; a chain "
                         "names one or more faces, each once");
    }
    return {};
}

std::vector<std::byte> writeFontSet(const FontSet& set) {
    BinaryWriter out;
    out.u32(kMagic);
    out.u32(kVersion);
    out.u32(static_cast<std::uint32_t>(set.faces.size()));
    for (const FontSet::Face& face : set.faces) {
        out.string(face.name);
        out.u64(face.font.high);
        out.u64(face.font.low);
    }
    writeChain(out, set.fallback);
    out.u32(static_cast<std::uint32_t>(set.locales.size()));
    for (const FontSet::Locale& locale : set.locales) {
        out.string(locale.name);
        writeChain(out, locale.chain);
    }
    return out.take();
}

Result<FontSet> readFontSet(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    const std::uint32_t magic = in.u32();
    if (magic != kMagic || in.u32() != kVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a .kfontset of this version (re-cook the source)");
    }
    FontSet set;
    const std::uint32_t faces = in.u32();
    for (std::uint32_t i = 0; in.ok() && i < faces; ++i) {
        FontSet::Face& face = set.faces.emplace_back();
        face.name = in.string();
        face.font.high = in.u64();
        face.font.low = in.u64();
    }
    readChain(in, set.fallback);
    const std::uint32_t locales = in.u32();
    for (std::uint32_t i = 0; in.ok() && i < locales; ++i) {
        FontSet::Locale& locale = set.locales.emplace_back();
        locale.name = in.string();
        readChain(in, locale.chain);
    }
    if (!in.ok() || in.remaining() != 0) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kfontset");
    }
    return validateFontSet(set).transform([&] { return std::move(set); });
}

Result<UiFonts> UiFonts::load(const AssetLibrary& assets, const Guid& set) {
    const auto content =
        assets.read(set, cooked::AssetType::FontSet).and_then([](const auto& bytes) {
            return readFontSet(bytes);
        });
    if (!content) {
        return std::unexpected(content.error());
    }
    UiFonts out;
    for (const FontSet::Face& face : content->faces) {
        const auto font =
            assets.read(face.font, cooked::AssetType::Font).and_then([&out](const auto& bytes) {
                return out.library_.addFont(bytes);
            });
        if (!font) {
            return makeError(font.error().code,
                             std::format("font '{}': {}", face.name, font.error().message));
        }
        out.faces_.push_back({.name = face.name, .fonts = {*font}});
    }
    const auto chainOf = [&out](const FontSet::Chain& chain) {
        std::vector<render_2d::FontId> fonts;
        fonts.reserve(chain.size());
        for (const std::uint32_t face : chain) {
            fonts.push_back(out.faces_[face].fonts.front());
        }
        return fonts;
    };
    out.fallback_ = chainOf(content->fallback);
    for (const FontSet::Locale& locale : content->locales) {
        out.locales_.push_back({.name = locale.name, .fonts = chainOf(locale.chain)});
    }
    return out;
}

std::span<const render_2d::FontId> UiFonts::chain(std::string_view locale) const {
    const auto found = std::ranges::find(locales_, locale, &Named::name);
    return found != locales_.end() ? found->fonts : fallback_;
}

std::optional<render_2d::FontId> UiFonts::face(std::string_view name) const {
    const auto found = std::ranges::find(faces_, name, &Named::name);
    return found != faces_.end() ? std::optional(found->fonts.front()) : std::nullopt;
}

} // namespace kagami::runtime
