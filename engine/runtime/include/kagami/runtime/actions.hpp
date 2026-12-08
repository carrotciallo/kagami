// SPDX-License-Identifier: Apache-2.0
#pragma once

// Action-mapped input (Charter §18, docs/input.md): named actions bound to keys, mouse and
// gamepad inputs, with deadzones and response curves. ActionMapper consumes timestamped
// platform events, assigns each to the fixed-step tick it belongs to, and samples one
// ActionState per tick; the simulation receives it through the SetActionState command, so the
// journal records the input stream that replays reproduce. The mapper also tracks the device
// family used last, for button glyphs.

#include <kagami/core/binary_io.hpp>
#include <kagami/core/error.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/input.hpp>

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace kagami::runtime {

inline constexpr std::size_t kMaxButtonActions = 64;
inline constexpr std::size_t kMaxAxisSlots = 16;

/// The action input of one tick. Button action i is bit i; axis and stick actions occupy one
/// or two consecutive axis slots (stick: x right, then y up).
struct ActionState {
    std::uint64_t held = 0;     ///< Held at the end of the tick.
    std::uint64_t pressed = 0;  ///< Went down during the tick (also when released again).
    std::uint64_t released = 0; ///< Went up during the tick.
    std::array<float, kMaxAxisSlots> axes{};

    friend bool operator==(const ActionState&, const ActionState&) = default;
};

void write(BinaryWriter& out, const ActionState& state);
void read(BinaryReader& in, ActionState& state);
/// Finite axes, and pressed/released consistent with held.
[[nodiscard]] Result<void> validateActionState(const ActionState& state);

// --- Response --------------------------------------------------------------------------------

enum class ResponseCurve : std::uint8_t {
    Linear,
    Power, ///< t^exponent: finer control near the center for exponent > 1.
};

struct AxisResponse {
    float deadzone = 0.15F;   ///< Magnitudes at or below map to 0.
    float saturation = 0.95F; ///< Magnitudes at or above map to 1.
    ResponseCurve curve = ResponseCurve::Linear;
    float exponent = 2.0F;
};

/// sign(v) * curve((|v| - deadzone) / (saturation - deadzone)), clamped to [-1, 1].
[[nodiscard]] float applyResponse(float value, const AxisResponse& response) noexcept;
/// Radial: the stick's magnitude goes through applyResponse, its direction is kept.
[[nodiscard]] std::array<float, 2> applyRadialResponse(float x, float y,
                                                       const AxisResponse& response) noexcept;

// --- Bindings ----------------------------------------------------------------------------------

enum class ActionKind : std::uint8_t {
    Button, ///< Digital; one bit.
    Axis,   ///< One slot in [-1, 1] (mouse motion may exceed it).
    Stick,  ///< Two slots, radial response.
};

enum class GamepadStick : std::uint8_t { Left, Right };

/// Button: held while down. Axis (KeyAxisBinding) and Stick (KeyStickBinding) use pairs.
struct KeyBinding {
    platform::KeyCode key = platform::KeyCode::Unknown;
};
struct MouseButtonBinding {
    platform::MouseButton button = platform::MouseButton::Left;
};
struct GamepadButtonBinding {
    platform::GamepadButton button = platform::GamepadButton::South;
};
/// Axis: the response-shaped value. Button: held while the shaped value >= pressThreshold.
struct GamepadAxisBinding {
    platform::GamepadAxis axis = platform::GamepadAxis::LeftTrigger;
};
/// Axis from two keys: -1, 0 or +1.
struct KeyAxisBinding {
    platform::KeyCode negative = platform::KeyCode::Unknown;
    platform::KeyCode positive = platform::KeyCode::Unknown;
};
struct GamepadStickBinding {
    GamepadStick stick = GamepadStick::Left;
};
/// Stick from four keys; diagonals are normalized to unit length.
struct KeyStickBinding {
    platform::KeyCode up = platform::KeyCode::W;
    platform::KeyCode down = platform::KeyCode::S;
    platform::KeyCode left = platform::KeyCode::A;
    platform::KeyCode right = platform::KeyCode::D;
};
/// Stick from relative pointer motion during the tick (pixels times scale; +y is up).
struct MouseMotionBinding {
    float scale = 1.0F;
};

using Binding =
    std::variant<KeyBinding, MouseButtonBinding, GamepadButtonBinding, GamepadAxisBinding,
                 KeyAxisBinding, GamepadStickBinding, KeyStickBinding, MouseMotionBinding>;

struct ActionDesc {
    std::string name;
    ActionKind kind = ActionKind::Button;
    std::vector<Binding> bindings;
    AxisResponse response;
    float pressThreshold = 0.5F; ///< Button actions bound to gamepad axes.
};

/// Where an action lives in ActionState: a bit for buttons, the first axis slot otherwise.
struct ActionSlot {
    ActionKind kind = ActionKind::Button;
    std::uint8_t index = 0;
};

class ActionMap {
public:
    /// Fails on duplicate or empty names, bindings that do not fit the action kind, invalid
    /// responses, or more than kMaxButtonActions buttons / kMaxAxisSlots axis slots.
    [[nodiscard]] static Result<ActionMap> create(std::vector<ActionDesc> actions);

    [[nodiscard]] std::span<const ActionDesc> actions() const noexcept { return actions_; }
    [[nodiscard]] ActionSlot slot(std::size_t action) const noexcept { return slots_.at(action); }
    [[nodiscard]] std::optional<std::size_t> find(std::string_view name) const noexcept;

private:
    std::vector<ActionDesc> actions_;
    std::vector<ActionSlot> slots_;
};

[[nodiscard]] inline bool held(const ActionState& state, ActionSlot slot) noexcept {
    return ((state.held >> slot.index) & 1U) != 0;
}
[[nodiscard]] inline bool pressed(const ActionState& state, ActionSlot slot) noexcept {
    return ((state.pressed >> slot.index) & 1U) != 0;
}

// --- Glyphs ------------------------------------------------------------------------------------

/// Which prompts to show: keyboard/mouse, or the family of the gamepad used last.
enum class GlyphSet : std::uint8_t { KeyboardMouse, Xbox, PlayStation, Nintendo, GenericGamepad };

/// The label of a gamepad button in a glyph set ("A" / "Cross" / "B" for South).
[[nodiscard]] std::string_view gamepadButtonGlyph(platform::GamepadButton button,
                                                  GlyphSet set) noexcept;

// --- Mapper --------------------------------------------------------------------------------------

class ActionMapper {
public:
    explicit ActionMapper(ActionMap map);

    /// Queues an event for the tick its timestamp falls in.
    void push(const platform::WindowEvent& event);
    void push(const platform::GamepadEvent& event);

    /// Applies the queued events stamped before `tickEndNs` in timestamp order and returns the
    /// tick's action state. Later events stay queued for later ticks; events stamped before an
    /// already sampled tick end count toward this tick.
    [[nodiscard]] ActionState sample(std::uint64_t tickEndNs);

    /// Last-used device family; switches on deliberate input only (a press, or a stick or
    /// trigger beyond its deadzone, or pointer motion), not on stick noise.
    [[nodiscard]] GlyphSet glyphSet() const noexcept { return glyphSet_; }
    /// The binding of `action` to show for the current glyph set (its first binding of that
    /// device family), or null when it has none.
    [[nodiscard]] const Binding* promptBinding(std::size_t action) const noexcept;
    [[nodiscard]] const ActionMap& map() const noexcept { return map_; }

private:
    struct Pad {
        std::uint32_t id = 0;
        platform::GamepadFamily family = platform::GamepadFamily::Generic;
        std::bitset<static_cast<std::size_t>(platform::GamepadButton::Count)> buttons;
        std::array<float, static_cast<std::size_t>(platform::GamepadAxis::Count)> axes{};
    };
    using Payload = std::variant<platform::WindowEventPayload, platform::GamepadEventPayload>;
    struct Queued {
        std::uint64_t timestampNs = 0;
        std::uint64_t sequence = 0; ///< Arrival order among equal timestamps.
        Payload payload;
    };

    void apply(const platform::WindowEventPayload& payload);
    void apply(const platform::GamepadEventPayload& payload);
    void noteKeyboardMouse(bool deliberate) noexcept;
    [[nodiscard]] std::uint64_t heldMask() const;
    /// Axis value (x only) or stick value of an analog action.
    [[nodiscard]] std::array<float, 2> analogValue(const ActionDesc& action) const;
    [[nodiscard]] float keyAxis(platform::KeyCode negative,
                                platform::KeyCode positive) const noexcept;
    [[nodiscard]] float gamepadAxis(platform::GamepadAxis axis) const;
    [[nodiscard]] std::array<float, 2> gamepadStick(GamepadStick stick,
                                                    const AxisResponse& response) const;
    [[nodiscard]] bool keyDown(platform::KeyCode key) const noexcept;

    ActionMap map_;
    std::vector<Queued> queue_;
    std::uint64_t sequence_ = 0;
    std::bitset<static_cast<std::size_t>(platform::KeyCode::Count)> keys_;
    std::bitset<8> mouseButtons_;
    std::array<double, 2> mouseMotion_{};          ///< Pixels this tick; +y down as delivered.
    std::optional<std::array<double, 2>> pointer_; ///< Last absolute pointer position.
    std::vector<Pad> pads_;
    std::uint64_t held_ = 0;
    std::uint64_t pressed_ = 0;
    std::uint64_t released_ = 0;
    GlyphSet glyphSet_ = GlyphSet::KeyboardMouse;
};

} // namespace kagami::runtime
