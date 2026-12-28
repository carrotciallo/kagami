// SPDX-License-Identifier: Apache-2.0
#include "field_values.hpp"

#include "parse_number.hpp"

#include <kagami/core/color.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <ranges>
#include <utility>

namespace kagami::editor {
namespace {

using reflect::FieldInfo;
using reflect::FieldKind;
using reflect::FieldUse;
using widgets::Numbers;
using widgets::VectorField;

[[nodiscard]] bool isInteger(Scalar scalar) {
    return scalar == Scalar::Int32 || scalar == Scalar::UInt32;
}

/// Of the numbers as the field shows them.
struct Range {
    double least;
    double most;
};
[[nodiscard]] Range rangeOf(const FieldInfo& field, Scalar scalar) {
    const double unit = field.hints.use == FieldUse::Radians ? kDegrees : 1.0;
    const auto within = [&](double low, double high) {
        return Range{.least = std::max(field.hints.least, low / unit) * unit,
                     .most = std::min(field.hints.most, high / unit) * unit};
    };
    switch (scalar) {
    case Scalar::Float: {
        constexpr double kMost = std::numeric_limits<float>::max();
        return within(-kMost, kMost);
    }
    case Scalar::Double: {
        constexpr double kMost = 1e300;
        return within(-kMost, kMost);
    }
    case Scalar::Int32:
        return within(std::numeric_limits<std::int32_t>::min(),
                      std::numeric_limits<std::int32_t>::max());
    case Scalar::UInt32:
        return within(0.0, std::numeric_limits<std::uint32_t>::max());
    }
    std::unreachable();
}

/// How far a drag goes and how many digits show.
void setSteps(Numbers& numbers, const FieldInfo& field, Scalar scalar) {
    const double span = numbers.most - numbers.least;
    if (isInteger(scalar)) {
        constexpr double kWide = 1e6;
        numbers.step = span < kWide ? std::max(0.05, span / 500.0) : 0.05;
        numbers.decimals = 0;
    } else if (field.hints.use == FieldUse::Radians) {
        numbers.step = 0.25;
        numbers.decimals = 2;
    } else if (constexpr double kNarrow = 20.0; span <= kNarrow) {
        numbers.step = span / 300.0;
    } else if (numbers.least >= 0.0 &&
               (numbers.values.size() == 1 || field.hints.use == FieldUse::Radiance)) {
        numbers.step = 0.005;
        numbers.relative = true;
        numbers.adaptive = true;
    }
}

} // namespace

Vec3d toDegrees(const Quat& q) {
    const double x = q.x;
    const double y = q.y;
    const double z = q.z;
    const double w = q.w;
    const double sine = std::clamp(2.0 * ((w * x) - (y * z)), -1.0, 1.0);
    Vec3d out{std::asin(sine), 0.0, 0.0};
    if (std::abs(sine) > 0.99999) { // Looking straight up or down, Y and Z turn about one axis.
        out.y = std::atan2(-2.0 * ((x * z) - (w * y)), 1.0 - (2.0 * ((y * y) + (z * z))));
    } else {
        out.y = std::atan2(2.0 * ((x * z) + (w * y)), 1.0 - (2.0 * ((x * x) + (y * y))));
        out.z = std::atan2(2.0 * ((x * y) + (w * z)), 1.0 - (2.0 * ((x * x) + (z * z))));
    }
    return {out.x * kDegrees, out.y * kDegrees, out.z * kDegrees};
}

Quat fromDegrees(const Vec3d& degrees) {
    const auto turn = [](const Vec3& axis, double angle) {
        return quatFromAxisAngle(axis, static_cast<float>(angle / kDegrees));
    };
    return normalize(turn({0, 1, 0}, degrees.y) * turn({1, 0, 0}, degrees.x) *
                     turn({0, 0, 1}, degrees.z));
}

Shape shapeOf(FieldKind kind) {
    switch (kind) {
    case FieldKind::Float:
        return {Scalar::Float, 1};
    case FieldKind::Float2:
        return {Scalar::Float, 2};
    case FieldKind::Float3:
        return {Scalar::Float, 3};
    case FieldKind::Float4:
        return {Scalar::Float, 4};
    case FieldKind::Double:
        return {Scalar::Double, 1};
    case FieldKind::Double3:
        return {Scalar::Double, 3};
    case FieldKind::Int32:
        return {Scalar::Int32, 1};
    case FieldKind::UInt32:
        return {Scalar::UInt32, 1};
    case FieldKind::UInt2:
        return {Scalar::UInt32, 2};
    case FieldKind::UInt3:
        return {Scalar::UInt32, 3};
    case FieldKind::UInt4:
        return {Scalar::UInt32, 4};
    case FieldKind::UInt64:
    case FieldKind::Quat:
    case FieldKind::Float3x3:
    case FieldKind::Float3x4:
    case FieldKind::Float4x4:
    case FieldKind::Address:
    case FieldKind::Guid:
    case FieldKind::Entity:
    case FieldKind::String64:
    case FieldKind::Enum:
    case FieldKind::Struct:
    case FieldKind::Padding:
        return {};
    }
    std::unreachable();
}

double loadNumber(Scalar scalar, std::span<const std::byte> bytes, std::size_t index) {
    switch (scalar) {
    case Scalar::Float:
        return static_cast<double>(load<float>(bytes, index));
    case Scalar::Double:
        return load<double>(bytes, index);
    case Scalar::Int32:
        return load<std::int32_t>(bytes, index);
    case Scalar::UInt32:
        return load<std::uint32_t>(bytes, index);
    }
    std::unreachable();
}

void storeNumber(Scalar scalar, std::span<std::byte> bytes, std::size_t index, double value) {
    switch (scalar) {
    case Scalar::Float:
        store(bytes, static_cast<float>(value), index);
        return;
    case Scalar::Double:
        store(bytes, value, index);
        return;
    case Scalar::Int32:
        store(bytes, static_cast<std::int32_t>(std::llround(value)), index);
        return;
    case Scalar::UInt32:
        store(bytes, static_cast<std::uint32_t>(std::llround(value)), index);
        return;
    }
}

std::string bitsText(std::uint32_t bits) {
    std::string text;
    for (std::uint32_t first = 0; first < 32; ++first) {
        if (((bits >> first) & 1U) == 0) {
            continue;
        }
        std::uint32_t last = first;
        while (last < 31 && ((bits >> (last + 1)) & 1U) != 0) {
            ++last;
        }
        text += text.empty() ? "" : ", ";
        text += first == last ? std::format("{}", first) : std::format("{}-{}", first, last);
        first = last;
    }
    return text;
}

std::optional<std::uint32_t> parseBits(std::string_view text, std::uint32_t most) {
    std::string dense;
    std::ranges::copy_if(text, std::back_inserter(dense), [](char c) { return c != ' '; });
    std::uint32_t bits = 0;
    if (dense.empty()) {
        return bits;
    }
    for (const auto part : dense | std::views::split(',')) {
        const std::string_view range(part.begin(), part.end());
        const std::size_t dash = range.find('-');
        const auto first = app::parseNumber<std::uint32_t>(range.substr(0, dash));
        const auto last = dash == std::string_view::npos
                              ? first
                              : app::parseNumber<std::uint32_t>(range.substr(dash + 1));
        if (!first || !last || *first > *last || *last > most) {
            return std::nullopt;
        }
        for (std::uint32_t bit = *first; bit <= *last; ++bit) {
            bits |= 1U << bit;
        }
    }
    return bits;
}

bool isColor(FieldUse use) {
    return use == FieldUse::Color || use == FieldUse::ColorRec709;
}

widgets::Color toPicker(FieldUse use, const Vec3& color) {
    static constexpr Mat3d kToRec709 = inverse(color::kRec709ToRec2020);
    Vec3d linear{color.x, color.y, color.z};
    if (use == FieldUse::Color) {
        linear = kToRec709 * linear;
    }
    const auto part = [](double value) { return std::clamp(value, 0.0, 1.0); };
    return {part(linear.x), part(linear.y), part(linear.z)};
}
Vec3 fromPicker(FieldUse use, const widgets::Color& color) {
    Vec3d linear{color[0], color[1], color[2]};
    if (use == FieldUse::Color) {
        linear = color::kRec709ToRec2020 * linear;
    }
    const auto part = [](double value) { return static_cast<float>(std::clamp(value, 0.0, 1.0)); };
    return {part(linear.x), part(linear.y), part(linear.z)};
}

bool storeText(std::span<std::byte> bytes, std::string_view text) {
    std::array<char, 64> field{};
    if (text.size() >= field.size()) {
        return false;
    }
    std::ranges::copy(text, field.begin());
    store(bytes, field);
    return true;
}

Numbers numbersOf(const FieldInfo& field, std::span<const std::byte> bytes) {
    const Shape shape = shapeOf(field.kind);
    const Range range = rangeOf(field, shape.scalar);
    Numbers out{.least = range.least, .most = range.most};
    const bool radians = field.hints.use == FieldUse::Radians;
    for (std::size_t i = 0; i < shape.count; ++i) {
        out.values.push_back(loadNumber(shape.scalar, bytes, i) * (radians ? kDegrees : 1.0));
    }
    if (field.hints.use == FieldUse::Radiance) {
        out.labels = VectorField::Labels::Color;
    }
    setSteps(out, field, shape.scalar);
    if (shape.count == 1) {
        out.unit = (radians ? "°" : "") + std::string(field.hints.unit);
    }
    return out;
}

bool matters(const reflect::TypeInfo& type, const FieldInfo& field,
             std::span<const std::byte> bytes) {
    if (field.hints.whenValues == 0) {
        return true;
    }
    const auto value = load<std::uint32_t>(elementOf(type.fields[field.hints.whenField], 0, bytes));
    return ((field.hints.whenValues >> value) & 1U) != 0;
}

} // namespace kagami::editor
