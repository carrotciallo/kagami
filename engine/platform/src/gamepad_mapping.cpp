// SPDX-License-Identifier: Apache-2.0
#include "gamepad_mapping.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <memory>
#include <utility>

namespace kagami::platform::detail {
namespace {

struct NamedButton {
    std::string_view name;
    GamepadButton button;
};
constexpr std::array kButtonNames{
    NamedButton{"a", GamepadButton::South},
    NamedButton{"b", GamepadButton::East},
    NamedButton{"x", GamepadButton::West},
    NamedButton{"y", GamepadButton::North},
    NamedButton{"back", GamepadButton::Back},
    NamedButton{"guide", GamepadButton::Guide},
    NamedButton{"start", GamepadButton::Start},
    NamedButton{"leftstick", GamepadButton::LeftStick},
    NamedButton{"rightstick", GamepadButton::RightStick},
    NamedButton{"leftshoulder", GamepadButton::LeftShoulder},
    NamedButton{"rightshoulder", GamepadButton::RightShoulder},
    NamedButton{"dpup", GamepadButton::DpadUp},
    NamedButton{"dpdown", GamepadButton::DpadDown},
    NamedButton{"dpleft", GamepadButton::DpadLeft},
    NamedButton{"dpright", GamepadButton::DpadRight},
    NamedButton{"misc1", GamepadButton::Misc1},
    NamedButton{"paddle1", GamepadButton::RightPaddle1},
    NamedButton{"paddle2", GamepadButton::LeftPaddle1},
    NamedButton{"paddle3", GamepadButton::RightPaddle2},
    NamedButton{"paddle4", GamepadButton::LeftPaddle2},
    NamedButton{"touchpad", GamepadButton::Touchpad},
};

struct NamedAxis {
    std::string_view name;
    GamepadAxis axis;
};
constexpr std::array kAxisNames{
    NamedAxis{"leftx", GamepadAxis::LeftX},
    NamedAxis{"lefty", GamepadAxis::LeftY},
    NamedAxis{"rightx", GamepadAxis::RightX},
    NamedAxis{"righty", GamepadAxis::RightY},
    NamedAxis{"lefttrigger", GamepadAxis::LeftTrigger},
    NamedAxis{"righttrigger", GamepadAxis::RightTrigger},
};

/// Parses all of `text` as an unsigned number in `base`.
template <typename T>
bool parseNumber(std::string_view text, T& value, int base = 10) noexcept {
    const char* last = std::to_address(text.end());
    const auto [end, ec] = std::from_chars(std::to_address(text.begin()), last, value, base);
    return ec == std::errc{} && end == last;
}

std::optional<std::uint8_t> parseIndex(std::string_view text) noexcept {
    std::uint8_t value = 0;
    return parseNumber(text, value) ? std::optional(value) : std::nullopt;
}

/// "b3", "a2", "+a1", "-a1", "a2~", "h0.4".
std::optional<MappingInput> parseInput(std::string_view text) noexcept {
    AxisRange range = AxisRange::Full;
    if (text.starts_with('+') || text.starts_with('-')) {
        range = text.front() == '+' ? AxisRange::Positive : AxisRange::Negative;
        text.remove_prefix(1);
    }
    bool invert = false;
    if (text.ends_with('~')) {
        invert = true;
        text.remove_suffix(1);
    }
    if (text.size() < 2) {
        return std::nullopt;
    }
    const char kind = text.front();
    text.remove_prefix(1);
    if (kind == 'a') {
        const auto index = parseIndex(text);
        return index ? std::optional<MappingInput>(AxisInput{*index, range, invert}) : std::nullopt;
    }
    if (range != AxisRange::Full || invert) {
        return std::nullopt; // Range and inversion apply to axes only.
    }
    if (kind == 'b') {
        std::uint16_t index = 0;
        return parseNumber(text, index) ? std::optional<MappingInput>(ButtonInput{index})
                                        : std::nullopt;
    }
    const std::size_t dot = text.find('.');
    if (kind != 'h' || dot == std::string_view::npos) {
        return std::nullopt;
    }
    const auto index = parseIndex(text.substr(0, dot));
    const auto mask = parseIndex(text.substr(dot + 1));
    if (!index || !mask || *mask == 0 || *mask > 15) {
        return std::nullopt;
    }
    return HatInput{*index, *mask};
}

/// "a", "leftx", "+leftx", "-lefty"; nullopt for names this engine does not expose.
std::optional<MappingOutput> parseOutput(std::string_view name) noexcept {
    AxisRange range = AxisRange::Full;
    if (name.starts_with('+') || name.starts_with('-')) {
        range = name.front() == '+' ? AxisRange::Positive : AxisRange::Negative;
        name.remove_prefix(1);
    }
    for (const NamedAxis& axis : kAxisNames) {
        if (axis.name == name) {
            return AxisOutput{axis.axis, range};
        }
    }
    if (range != AxisRange::Full) {
        return std::nullopt;
    }
    for (const NamedButton& button : kButtonNames) {
        if (button.name == name) {
            return button.button;
        }
    }
    return std::nullopt;
}

std::uint16_t crc16(std::string_view bytes) noexcept {
    // CRC-16/ARC, as SDL_crc16.
    std::uint32_t crc = 0;
    for (const char c : bytes) {
        crc ^= static_cast<std::uint8_t>(c);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) != 0 ? (crc >> 1U) ^ 0xA001U : crc >> 1U;
        }
    }
    return static_cast<std::uint16_t>(crc);
}

void putWord(JoystickGuid& guid, std::size_t word, std::uint16_t value) noexcept {
    guid.at(word * 2) = static_cast<std::uint8_t>(value & 0xFFU);
    guid.at((word * 2) + 1) = static_cast<std::uint8_t>(value >> 8U);
}

} // namespace

std::optional<JoystickGuid> parseJoystickGuid(std::string_view hex) noexcept {
    JoystickGuid guid{};
    if (hex.size() != guid.size() * 2) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < guid.size(); ++i) {
        if (!parseNumber(hex.substr(i * 2, 2), guid.at(i), 16)) {
            return std::nullopt;
        }
    }
    return guid;
}

JoystickGuid linuxJoystickGuid(std::uint16_t bus, std::uint16_t vendor, std::uint16_t product,
                               std::uint16_t version, std::string_view name) noexcept {
    JoystickGuid guid{};
    putWord(guid, 0, bus);
    putWord(guid, 1, crc16(name));
    putWord(guid, 2, vendor);
    putWord(guid, 4, product);
    putWord(guid, 6, version);
    return guid;
}

Result<std::optional<GamepadMapping>> parseMappingLine(std::string_view line,
                                                       std::string_view platform) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.remove_suffix(1);
    }
    if (line.empty() || line.front() == '#') {
        return std::nullopt;
    }
    const auto malformed = [&](std::string_view why) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("gamepad mapping '{}': {}", line.substr(0, 40), why));
    };
    std::vector<std::string_view> fields;
    for (std::size_t start = 0; start < line.size();) {
        const std::size_t comma = std::min(line.find(',', start), line.size());
        fields.push_back(line.substr(start, comma - start));
        start = comma + 1;
    }
    if (fields.size() < 2) {
        return malformed("expected GUID and name");
    }
    // Lines for other platforms are skipped unparsed, as are SDL's symbolic pseudo-GUID lines.
    const auto platformField = std::ranges::find_if(
        fields, [](std::string_view field) { return field.starts_with("platform:"); });
    if (platformField == fields.end() || platformField->substr(9) != platform) {
        return std::nullopt;
    }
    if (fields[0] == "xinput" || fields[0] == "default" || fields[0] == "hidapi") {
        return std::nullopt;
    }
    const auto guid = parseJoystickGuid(fields[0]);
    if (!guid) {
        return malformed("bad GUID");
    }
    GamepadMapping mapping{.guid = *guid, .name = std::string(fields[1]), .elements = {}};
    for (const std::string_view field : std::span(fields).subspan(2)) {
        const std::size_t colon = field.find(':');
        if (field.empty()) {
            continue;
        }
        if (colon == std::string_view::npos) {
            return malformed("field without ':'");
        }
        const std::string_view key = field.substr(0, colon);
        const std::string_view value = field.substr(colon + 1);
        const auto output = parseOutput(key);
        if (!output) {
            continue; // hint:, crc:, sdk>=:, misc2: and other fields this engine ignores.
        }
        const auto input = parseInput(value);
        if (!input) {
            return malformed(std::format("bad input '{}'", value));
        }
        mapping.elements.push_back(MappingElement{.input = *input, .output = *output});
    }
    return mapping;
}

MappingDb MappingDb::build(std::vector<GamepadMapping> mappings) {
    std::ranges::stable_sort(mappings, {}, &GamepadMapping::guid);
    MappingDb db;
    db.mappings_.reserve(mappings.size());
    for (auto& mapping : mappings) {
        if (!db.mappings_.empty() && db.mappings_.back().guid == mapping.guid) {
            db.mappings_.back() = std::move(mapping);
        } else {
            db.mappings_.push_back(std::move(mapping));
        }
    }
    return db;
}

Result<MappingDb> MappingDb::parse(std::string_view text, std::string_view platform) {
    std::vector<GamepadMapping> mappings;
    for (std::size_t start = 0; start < text.size();) {
        const std::size_t newline = std::min(text.find('\n', start), text.size());
        auto mapping = parseMappingLine(text.substr(start, newline - start), platform);
        if (!mapping) {
            return std::unexpected(mapping.error());
        }
        if (*mapping) {
            mappings.push_back(std::move(**mapping));
        }
        start = newline + 1;
    }
    return build(std::move(mappings));
}

const MappingDb& MappingDb::builtin() {
    static const MappingDb db = [] {
        std::vector<GamepadMapping> mappings;
        for (const std::string_view line : builtinGamepadDbLines()) {
            auto mapping = parseMappingLine(line, "Linux");
            KAGAMI_ASSERT(mapping.has_value(), "embedded gamepad mapping does not parse");
            if (*mapping) {
                mappings.push_back(std::move(**mapping));
            }
        }
        return build(std::move(mappings));
    }();
    return db;
}

const GamepadMapping* MappingDb::find(const JoystickGuid& guid) const noexcept {
    const auto lookup = [this](const JoystickGuid& key) -> const GamepadMapping* {
        const auto it = std::ranges::lower_bound(mappings_, key, {}, &GamepadMapping::guid);
        return it != mappings_.end() && it->guid == key ? &*it : nullptr;
    };
    JoystickGuid key = guid;
    if (const auto* exact = lookup(key)) {
        return exact;
    }
    putWord(key, 1, 0); // Name CRC.
    if (const auto* noCrc = lookup(key)) {
        return noCrc;
    }
    putWord(key, 6, 0); // Version.
    return lookup(key);
}

namespace {

/// An input's position within its range, 0..1; digital inputs are 0 or 1.
struct InputPosition {
    float t = 0.0F;
    bool digital = true;
    bool fullAxis = false; ///< A whole -1..1 axis, whose rest position is t = 0.5.
};

std::optional<InputPosition> position(const ButtonInput& input, const JoystickState& state) {
    if (input.index >= state.buttons.size()) {
        return std::nullopt;
    }
    return InputPosition{.t = state.buttons[input.index] != 0 ? 1.0F : 0.0F};
}

std::optional<InputPosition> position(const HatInput& input, const JoystickState& state) {
    if (input.index >= state.hats.size()) {
        return std::nullopt;
    }
    return InputPosition{.t = (state.hats[input.index] & input.mask) != 0 ? 1.0F : 0.0F};
}

/// Out of range (the other half of a half-axis input) is nullopt.
std::optional<InputPosition> position(const AxisInput& input, const JoystickState& state) {
    if (input.index >= state.axes.size()) {
        return std::nullopt;
    }
    const float v = input.invert ? -state.axes[input.index] : state.axes[input.index];
    switch (input.range) {
    case AxisRange::Full:
        return InputPosition{.t = (v + 1.0F) * 0.5F, .digital = false, .fullAxis = true};
    case AxisRange::Positive:
        return v >= 0.0F ? std::optional(InputPosition{.t = v, .digital = false}) : std::nullopt;
    case AxisRange::Negative:
        return v <= 0.0F ? std::optional(InputPosition{.t = -v, .digital = false}) : std::nullopt;
    }
    return std::nullopt;
}

void apply(GamepadButton button, InputPosition input, GamepadState& out) {
    // A whole axis presses past half of its positive travel, not at rest.
    if (input.t >= (input.fullAxis ? 0.75F : 0.5F)) {
        out.buttons.set(static_cast<std::size_t>(button));
    }
}

void apply(const AxisOutput& output, InputPosition input, GamepadState& out) {
    // A digital input drives an axis only while held, so several buttons can share one axis.
    if (input.digital && input.t < 0.5F) {
        return;
    }
    const bool trigger =
        output.axis == GamepadAxis::LeftTrigger || output.axis == GamepadAxis::RightTrigger;
    float value = input.t; // Triggers and positive halves.
    if (!trigger && output.range == AxisRange::Full) {
        value = (2.0F * input.t) - 1.0F;
    } else if (!trigger && output.range == AxisRange::Negative) {
        value = -input.t;
    }
    float& axis = out.axes.at(static_cast<std::size_t>(output.axis));
    value = std::clamp(value, -1.0F, 1.0F);
    // Half outputs combine: a resting half must not erase the other half's deflection.
    if (output.range != AxisRange::Full && std::abs(value) < std::abs(axis)) {
        return;
    }
    axis = value;
}

} // namespace

GamepadState mapJoystick(const GamepadMapping& mapping, const JoystickState& state) {
    GamepadState out;
    for (const MappingElement& element : mapping.elements) {
        const auto input =
            std::visit([&](const auto& in) { return position(in, state); }, element.input);
        if (input) {
            std::visit([&](const auto& output) { apply(output, *input, out); }, element.output);
        }
    }
    // SDL reports stick Y positive down; gamepad.hpp uses positive up (and no negative zero).
    for (const GamepadAxis axis : {GamepadAxis::LeftY, GamepadAxis::RightY}) {
        float& value = out.axes.at(static_cast<std::size_t>(axis));
        value = value == 0.0F ? 0.0F : -value;
    }
    return out;
}

// --- Hub -----------------------------------------------------------------------------------------

namespace {

/// Appends the events that turn `from` into `to`, buttons first, in enum order.
void diff(std::uint32_t id, const GamepadState& from, const GamepadState& to,
          std::uint64_t timestampNs, std::vector<GamepadEvent>& out) {
    for (std::size_t i = 0; i < kGamepadButtonCount; ++i) {
        if (from.buttons[i] != to.buttons[i]) {
            out.push_back({timestampNs, GamepadButtonEvent{.id = id,
                                                           .button = static_cast<GamepadButton>(i),
                                                           .pressed = to.buttons[i]}});
        }
    }
    for (std::size_t i = 0; i < kGamepadAxisCount; ++i) {
        if (from.axes.at(i) != to.axes.at(i)) {
            out.push_back({timestampNs, GamepadAxisEvent{.id = id,
                                                         .axis = static_cast<GamepadAxis>(i),
                                                         .value = to.axes.at(i)}});
        }
    }
}

} // namespace

void GamepadHub::connect(std::uint64_t key, const GamepadInfo& info, const GamepadState& initial,
                         std::uint64_t timestampNs, std::vector<GamepadEvent>& out) {
    KAGAMI_ASSERT(!connected(key), "gamepad key connected twice");
    const std::uint32_t id = nextId_++;
    pads_.push_back(Pad{.key = key, .id = id, .state = initial});
    out.push_back({timestampNs, GamepadConnectedEvent{.id = id, .info = info}});
    diff(id, GamepadState{}, initial, timestampNs, out);
}

void GamepadHub::update(std::uint64_t key, const GamepadState& state, std::uint64_t timestampNs,
                        std::vector<GamepadEvent>& out) {
    const auto pad = std::ranges::find(pads_, key, &Pad::key);
    KAGAMI_ASSERT(pad != pads_.end(), "update of an unknown gamepad key");
    diff(pad->id, pad->state, state, timestampNs, out);
    pad->state = state;
}

void GamepadHub::disconnect(std::uint64_t key, std::uint64_t timestampNs,
                            std::vector<GamepadEvent>& out) {
    const auto pad = std::ranges::find(pads_, key, &Pad::key);
    if (pad == pads_.end()) {
        return;
    }
    out.push_back({timestampNs, GamepadDisconnectedEvent{.id = pad->id}});
    pads_.erase(pad);
}

bool GamepadHub::connected(std::uint64_t key) const noexcept {
    return std::ranges::find(pads_, key, &Pad::key) != pads_.end();
}

// --- DualSense -----------------------------------------------------------------------------------

bool isDualSense(std::uint16_t vendor, std::uint16_t product) noexcept {
    constexpr std::uint16_t kSony = 0x054C;
    constexpr std::uint16_t kDualSense = 0x0CE6;
    constexpr std::uint16_t kDualSenseEdge = 0x0DF2;
    return vendor == kSony && (product == kDualSense || product == kDualSenseEdge);
}

std::optional<GamepadState> decodeDualSenseReport(std::span<const std::uint8_t> report) noexcept {
    constexpr std::size_t kUsbSize = 64;
    constexpr std::size_t kBluetoothSize = 78;
    std::size_t offset = 0;
    if (report.size() == kUsbSize && report[0] == 0x01) {
        offset = 1;
    } else if (report.size() == kBluetoothSize && report[0] == 0x31) {
        offset = 2; // Report id, then a sequence/tag byte.
    } else {
        return std::nullopt;
    }
    const std::span<const std::uint8_t> data = report.subspan(offset);
    const auto stick = [&](std::size_t i) {
        return std::clamp((static_cast<float>(data[i]) - 128.0F) / 127.0F, -1.0F, 1.0F);
    };
    const auto trigger = [&](std::size_t i) { return static_cast<float>(data[i]) / 255.0F; };
    GamepadState state;
    // Byte 1/3 (Y) grow downward; gamepad.hpp's Y grows upward.
    state.axes = {stick(0), -stick(1), stick(2), -stick(3), trigger(4), trigger(5)};
    for (float& axis : state.axes) {
        axis = axis == 0.0F ? 0.0F : axis; // No negative zero.
    }
    const std::uint8_t b0 = data[7];
    const std::uint8_t b1 = data[8];
    const std::uint8_t b2 = data[9];
    const auto set = [&](GamepadButton button, bool on) {
        state.buttons.set(static_cast<std::size_t>(button), on);
    };
    // D-pad hat: 0 = up, clockwise in eighths, 8 = released.
    const unsigned hat = b0 & 0x0FU;
    set(GamepadButton::DpadUp, hat == 7 || hat <= 1);
    set(GamepadButton::DpadRight, hat >= 1 && hat <= 3);
    set(GamepadButton::DpadDown, hat >= 3 && hat <= 5);
    set(GamepadButton::DpadLeft, hat >= 5 && hat <= 7);
    set(GamepadButton::West, (b0 & 0x10U) != 0);  // Square
    set(GamepadButton::South, (b0 & 0x20U) != 0); // Cross
    set(GamepadButton::East, (b0 & 0x40U) != 0);  // Circle
    set(GamepadButton::North, (b0 & 0x80U) != 0); // Triangle
    set(GamepadButton::LeftShoulder, (b1 & 0x01U) != 0);
    set(GamepadButton::RightShoulder, (b1 & 0x02U) != 0);
    set(GamepadButton::Back, (b1 & 0x10U) != 0);  // Create
    set(GamepadButton::Start, (b1 & 0x20U) != 0); // Options
    set(GamepadButton::LeftStick, (b1 & 0x40U) != 0);
    set(GamepadButton::RightStick, (b1 & 0x80U) != 0);
    set(GamepadButton::Guide, (b2 & 0x01U) != 0);
    set(GamepadButton::Touchpad, (b2 & 0x02U) != 0);
    set(GamepadButton::Misc1, (b2 & 0x04U) != 0);        // Mute
    set(GamepadButton::LeftPaddle1, (b2 & 0x40U) != 0);  // Edge only
    set(GamepadButton::RightPaddle1, (b2 & 0x80U) != 0); // Edge only
    return state;
}

} // namespace kagami::platform::detail
