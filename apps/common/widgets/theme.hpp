// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <string_view>

namespace kagami::widgets {
/// What a field shows that stands for several values which differ.
inline constexpr std::string_view kMixed = "—";
} // namespace kagami::widgets

/// The tokens of RFC 0006 §6. Every component takes its values from here.
namespace kagami::widgets::theme {

inline constexpr std::uint32_t kWindow = 0x161616FFU; ///< Between panels.
inline constexpr std::uint32_t kHeader = 0x1C1C1CFFU;
inline constexpr std::uint32_t kPanel = 0x242424FFU;
inline constexpr std::uint32_t kSection = 0x2C2C2CFFU;
inline constexpr std::uint32_t kField = 0x181818FFU;
inline constexpr std::uint32_t kButton = 0x343434FFU;
inline constexpr std::uint32_t kRaised = 0x383838FFU; ///< Under the pointer.
inline constexpr std::uint32_t kButtonRaised = 0x444444FFU;
inline constexpr std::uint32_t kEdge = 0x3E3E3EFFU;
inline constexpr std::uint32_t kThumb = 0x5A5A5AFFU;
inline constexpr std::uint32_t kBackdrop = 0x00000099U; ///< Behind a dialog.
inline constexpr std::uint32_t kPrimary = 0xEDEDEDFFU;
inline constexpr std::uint32_t kText = 0xD6D6D6FFU;
inline constexpr std::uint32_t kSecondary = 0xA4A4A4FFU;
inline constexpr std::uint32_t kAccent = 0xF0AD45FFU;
inline constexpr std::uint32_t kOnAccent = 0x1C1405FFU;
inline constexpr std::uint32_t kSelected = 0x4A3817FFU; ///< Accent under a row.
inline constexpr std::uint32_t kSelectedText = 0xFFD28AFFU;
inline constexpr std::uint32_t kAxisX = 0xE5736DFFU;
inline constexpr std::uint32_t kAxisY = 0x86C566FFU;
inline constexpr std::uint32_t kAxisZ = 0x719DF2FFU;
inline constexpr std::uint32_t kDanger = 0xE5736DFFU;
inline constexpr std::uint32_t kOnDanger = 0x240B09FFU;
inline constexpr std::uint32_t kGood = 0x86C566FFU;
inline constexpr float kFont = 12.0F;
inline constexpr float kNumberFont = 11.0F; ///< Its font is wider than that of the text.
inline constexpr float kTitleFont = 14.0F;
inline constexpr float kRow = 24.0F;
inline constexpr float kMenuRow = 26.0F;
inline constexpr float kRadius = 3.0F;
inline constexpr float kFloatingRadius = 7.0F;
inline constexpr float kFade = 0.12F; ///< Seconds.
inline constexpr render_2d::UiShadow kFloating{
    .color = 0x00000080U, .blur = 28.0F, .offsetY = 8.0F};

} // namespace kagami::widgets::theme
