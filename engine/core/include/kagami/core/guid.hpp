// SPDX-License-Identifier: Apache-2.0
#pragma once

// Stable asset identity (Charter §20): 128-bit GUIDs, written as RFC 9562 UUID text
// ("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", lowercase). The null GUID means "no asset".

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace kagami {

struct Guid {
    std::uint64_t high = 0;
    std::uint64_t low = 0;

    [[nodiscard]] constexpr bool isNull() const noexcept { return high == 0 && low == 0; }
    friend constexpr auto operator<=>(const Guid&, const Guid&) noexcept = default;
};

[[nodiscard]] std::string toString(const Guid& guid);
/// Accepts only the canonical 36-character form (either case).
[[nodiscard]] std::optional<Guid> parseGuid(std::string_view text) noexcept;
/// Deterministic child GUID (UUIDv8) for a sub-asset `path` of `parent`.
[[nodiscard]] Guid deriveGuid(const Guid& parent, std::string_view path) noexcept;
/// Random UUIDv4 from std::random_device (the OS entropy source). Tools only: never call it in
/// simulation code, which must stay deterministic (Charter §4).
[[nodiscard]] Guid randomGuid();

} // namespace kagami
