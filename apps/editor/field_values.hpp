// SPDX-License-Identifier: Apache-2.0
#pragma once

// The bytes of the fields of a component as the values that the inspector shows.

#include "properties.hpp"

#include <kagami/core/math.hpp>
#include <kagami/core/reflection.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace kagami::editor {

inline constexpr double kDegrees = 180.0 / std::numbers::pi;

/// Degrees about X, Y and Z of a rotation that turns about Z first, then X, then Y.
[[nodiscard]] Vec3d toDegrees(const Quat& q);
[[nodiscard]] Quat fromDegrees(const Vec3d& degrees);

template <typename T>
[[nodiscard]] T load(std::span<const std::byte> bytes, std::size_t index = 0) {
    T value{};
    std::memcpy(&value, bytes.subspan(index * sizeof(T), sizeof(T)).data(), sizeof(T));
    return value;
}
template <typename T>
void store(std::span<std::byte> bytes, const T& value, std::size_t index = 0) {
    std::memcpy(bytes.subspan(index * sizeof(T), sizeof(T)).data(), &value, sizeof(T));
}

enum class Scalar : std::uint8_t { Float, Double, Int32, UInt32 };
struct Shape {
    Scalar scalar = Scalar::Float;
    std::size_t count = 0; ///< 0: not a row of numbers.
};
[[nodiscard]] Shape shapeOf(reflect::FieldKind kind);
[[nodiscard]] double loadNumber(Scalar scalar, std::span<const std::byte> bytes, std::size_t index);
/// `value` is within what the type holds.
void storeNumber(Scalar scalar, std::span<std::byte> bytes, std::size_t index, double value);
/// Of a field with a Shape. Angles are in degrees.
[[nodiscard]] widgets::Numbers numbersOf(const reflect::FieldInfo& field,
                                         std::span<const std::byte> bytes);

/// "0-3, 7" for a set of bits.
[[nodiscard]] std::string bitsText(std::uint32_t bits);
/// None if it is no such list or has a bit above `most`.
[[nodiscard]] std::optional<std::uint32_t> parseBits(std::string_view text, std::uint32_t most);

[[nodiscard]] bool isColor(reflect::FieldUse use);
/// For the picker, which knows no color outside of Rec.709.
[[nodiscard]] widgets::Color toPicker(reflect::FieldUse use, const Vec3& color);
[[nodiscard]] Vec3 fromPicker(reflect::FieldUse use, const widgets::Color& color);

/// Of a string64. False if it is too long.
[[nodiscard]] bool storeText(std::span<std::byte> bytes, std::string_view text);

/// The part of a field that is one element, in the struct.
template <typename Byte>
[[nodiscard]] std::span<Byte> elementOf(const reflect::FieldInfo& field, std::uint32_t element,
                                        std::span<Byte> bytes) {
    const std::uint32_t size = reflect::elementSize(field);
    return bytes.subspan(field.offset + (std::size_t{element} * size), size);
}

/// Whether the field has an effect with the other values of the struct.
[[nodiscard]] bool matters(const reflect::TypeInfo& type, const reflect::FieldInfo& field,
                           std::span<const std::byte> bytes);

} // namespace kagami::editor
