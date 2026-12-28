// SPDX-License-Identifier: Apache-2.0
#include <kagami/runtime/actions.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <type_traits>
#include <utility>

namespace kagami::runtime {
namespace {

using platform::GamepadAxis;
using platform::GamepadButton;

/// Stick or trigger magnitude that counts as deliberate input for glyph switching.
constexpr float kGlyphAxisThreshold = 0.5F;
/// Pointer travel (pixels) per event that counts as deliberate mouse use.
constexpr double kGlyphPointerPixels = 2.0;

// Which action kinds a binding may drive.
// A binding fits when its action kind matches and its enums are in range (ActionMap::create
// is the boundary for data-driven maps).
[[nodiscard]] bool validKey(platform::KeyCode key) {
    return key < platform::KeyCode::Count;
}
/// Largest |MouseMotionBinding::scale|; pixel deltas times it stay finite floats.
constexpr float kMaxMouseScale = 1e6F;

bool fits(const KeyBinding& b, ActionKind kind) {
    return kind == ActionKind::Button && validKey(b.key);
}
bool fits(const MouseButtonBinding& b, ActionKind kind) {
    return kind == ActionKind::Button && b.button <= platform::MouseButton::Other;
}
bool fits(const GamepadButtonBinding& b, ActionKind kind) {
    return kind == ActionKind::Button && b.button < platform::GamepadButton::Count;
}
bool fits(const GamepadAxisBinding& b, ActionKind kind) {
    return kind != ActionKind::Stick && b.axis < platform::GamepadAxis::Count;
}
bool fits(const KeyAxisBinding& b, ActionKind kind) {
    return kind == ActionKind::Axis && validKey(b.negative) && validKey(b.positive);
}
bool fits(const GamepadStickBinding& b, ActionKind kind) {
    return kind == ActionKind::Stick &&
           (b.stick == GamepadStick::Left || b.stick == GamepadStick::Right);
}
bool fits(const KeyStickBinding& b, ActionKind kind) {
    return kind == ActionKind::Stick && validKey(b.up) && validKey(b.down) && validKey(b.left) &&
           validKey(b.right);
}
bool fits(const MouseMotionBinding& b, ActionKind kind) {
    return kind == ActionKind::Stick && std::abs(b.scale) <= kMaxMouseScale; // False for NaN.
}

GlyphSet glyphSetOf(platform::GamepadFamily family) noexcept {
    switch (family) {
    case platform::GamepadFamily::Xbox:
        return GlyphSet::Xbox;
    case platform::GamepadFamily::PlayStation:
        return GlyphSet::PlayStation;
    case platform::GamepadFamily::Nintendo:
        return GlyphSet::Nintendo;
    case platform::GamepadFamily::Generic:
        return GlyphSet::GenericGamepad;
    }
    return GlyphSet::GenericGamepad;
}

Result<void> validateResponse(const ActionDesc& action) {
    const AxisResponse& r = action.response;
    const bool finite = std::isfinite(r.deadzone) && std::isfinite(r.saturation) &&
                        std::isfinite(r.exponent) && std::isfinite(action.pressThreshold);
    if (!finite || r.deadzone < 0.0F || r.saturation <= r.deadzone || r.saturation > 1.0F ||
        r.exponent <= 0.0F || r.exponent > 16.0F || action.pressThreshold <= 0.0F ||
        action.pressThreshold > 1.0F) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("action '{}': need 0 <= deadzone < saturation <= 1, "
                                     "0 < exponent <= 16 and 0 < pressThreshold <= 1",
                                     action.name));
    }
    return {};
}

/// The candidate with the largest magnitude (ties keep the earlier one).
float larger(float a, float b) noexcept {
    return std::fabs(b) > std::fabs(a) ? b : a;
}
std::array<float, 2> larger(std::array<float, 2> a, std::array<float, 2> b) noexcept {
    return std::hypot(b[0], b[1]) > std::hypot(a[0], a[1]) ? b : a;
}

} // namespace

// --- ActionState -------------------------------------------------------------------------------

void write(BinaryWriter& out, const ActionState& state) {
    out.u64(state.held);
    out.u64(state.pressed);
    out.u64(state.released);
    for (const float axis : state.axes) {
        out.f32(axis);
    }
}

void read(BinaryReader& in, ActionState& state) {
    state.held = in.u64();
    state.pressed = in.u64();
    state.released = in.u64();
    for (float& axis : state.axes) {
        axis = in.f32();
    }
}

Result<void> validateActionState(const ActionState& state) {
    if (!std::ranges::all_of(state.axes, [](float v) { return std::isfinite(v); })) {
        return makeError(ErrorCode::InvalidArgument, "action axes must be finite");
    }
    if ((state.pressed & ~state.held & ~state.released) != 0) {
        return makeError(ErrorCode::InvalidArgument,
                         "a pressed action must be held or released in the same tick");
    }
    return {};
}

// --- Response ----------------------------------------------------------------------------------

float applyResponse(float value, const AxisResponse& response) noexcept {
    if (!std::isfinite(value)) {
        return 0.0F;
    }
    const float magnitude = std::min(std::fabs(value), 1.0F);
    if (magnitude <= response.deadzone) {
        return 0.0F;
    }
    float t = std::clamp(
        (magnitude - response.deadzone) / (response.saturation - response.deadzone), 0.0F, 1.0F);
    switch (response.curve) {
    case ResponseCurve::Linear:
        break;
    case ResponseCurve::Power:
        t = std::pow(t, response.exponent);
        break;
    }
    return std::copysign(t, value);
}

std::array<float, 2> applyRadialResponse(float x, float y, const AxisResponse& response) noexcept {
    const float magnitude = std::hypot(x, y);
    if (!std::isfinite(magnitude) || magnitude == 0.0F) {
        return {0.0F, 0.0F};
    }
    const float shaped = applyResponse(magnitude, response);
    return {x / magnitude * shaped, y / magnitude * shaped};
}

InputDevice deviceOf(const Binding& binding) noexcept {
    const bool gamepad = std::holds_alternative<GamepadButtonBinding>(binding) ||
                         std::holds_alternative<GamepadAxisBinding>(binding) ||
                         std::holds_alternative<GamepadStickBinding>(binding);
    return gamepad ? InputDevice::Gamepad : InputDevice::KeyboardMouse;
}

// --- ActionMap ---------------------------------------------------------------------------------

Result<ActionMap> ActionMap::create(std::vector<ActionDesc> actions) {
    ActionMap map;
    std::size_t buttons = 0;
    std::size_t axes = 0;
    for (ActionDesc& action : actions) {
        if (action.name.empty() || map.find(action.name)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("action name '{}' is empty or duplicated", action.name));
        }
        for (const Binding& binding : action.bindings) {
            if (!std::visit([&](const auto& b) { return fits(b, action.kind); }, binding)) {
                return makeError(ErrorCode::InvalidArgument,
                                 std::format("action '{}': binding {} does not fit its kind or "
                                             "names an unknown input",
                                             action.name, binding.index()));
            }
        }
        if (auto valid = validateResponse(action); !valid) {
            return std::unexpected(valid.error());
        }
        std::size_t& counter = action.kind == ActionKind::Button ? buttons : axes;
        map.slots_.push_back(ActionSlot{action.kind, static_cast<std::uint8_t>(counter)});
        counter += action.kind == ActionKind::Stick ? 2 : 1;
        if (buttons > kMaxButtonActions || axes > kMaxAxisSlots) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("at most {} button actions and {} axis slots",
                                         kMaxButtonActions, kMaxAxisSlots));
        }
        map.actions_.push_back(std::move(action));
    }
    return map;
}

std::optional<std::size_t> ActionMap::find(std::string_view name) const noexcept {
    const auto it = std::ranges::find(actions_, name, &ActionDesc::name);
    return it != actions_.end() ? std::optional(static_cast<std::size_t>(it - actions_.begin()))
                                : std::nullopt;
}

// --- Glyphs ------------------------------------------------------------------------------------

std::string_view gamepadButtonGlyph(GamepadButton button, GlyphSet set) noexcept {
    struct Labels {
        std::string_view generic, xbox, playStation, nintendo;
    };
    static constexpr std::array<Labels, static_cast<std::size_t>(GamepadButton::Count)> kLabels{{
        {"South", "A", "Cross", "B"},
        {"East", "B", "Circle", "A"},
        {"West", "X", "Square", "Y"},
        {"North", "Y", "Triangle", "X"},
        {"Back", "View", "Create", "-"},
        {"Guide", "Xbox", "PS", "Home"},
        {"Start", "Menu", "Options", "+"},
        {"Left Stick", "LS", "L3", "L Stick"},
        {"Right Stick", "RS", "R3", "R Stick"},
        {"Left Shoulder", "LB", "L1", "L"},
        {"Right Shoulder", "RB", "R1", "R"},
        {"D-pad Up", "D-pad Up", "D-pad Up", "D-pad Up"},
        {"D-pad Down", "D-pad Down", "D-pad Down", "D-pad Down"},
        {"D-pad Left", "D-pad Left", "D-pad Left", "D-pad Left"},
        {"D-pad Right", "D-pad Right", "D-pad Right", "D-pad Right"},
        {"Misc", "Share", "Mute", "Capture"},
        {"Right Paddle 1", "P1", "RB Paddle", "Right Paddle 1"},
        {"Left Paddle 1", "P3", "LB Paddle", "Left Paddle 1"},
        {"Right Paddle 2", "P2", "Right Paddle 2", "Right Paddle 2"},
        {"Left Paddle 2", "P4", "Left Paddle 2", "Left Paddle 2"},
        {"Touchpad", "Touchpad", "Touchpad", "Touchpad"},
    }};
    const Labels& labels = kLabels.at(static_cast<std::size_t>(button));
    switch (set) {
    case GlyphSet::Xbox:
        return labels.xbox;
    case GlyphSet::PlayStation:
        return labels.playStation;
    case GlyphSet::Nintendo:
        return labels.nintendo;
    case GlyphSet::KeyboardMouse:
    case GlyphSet::GenericGamepad:
        return labels.generic;
    }
    return labels.generic;
}

// --- ActionMapper ------------------------------------------------------------------------------

ActionMapper::ActionMapper(ActionMap map) : map_(std::move(map)) {}

void ActionMapper::push(const platform::WindowEvent& event) {
    queue_.push_back(Queued{event.timestampNs, sequence_++, Payload(event.payload)});
}

void ActionMapper::push(const platform::GamepadEvent& event) {
    queue_.push_back(Queued{event.timestampNs, sequence_++, Payload(event.payload)});
}

ActionState ActionMapper::sample(std::uint64_t tickEndNs) {
    // Sources deliver in order, but window and gamepad streams interleave: merge by time.
    std::ranges::sort(queue_, [](const Queued& a, const Queued& b) {
        return std::pair(a.timestampNs, a.sequence) < std::pair(b.timestampNs, b.sequence);
    });
    const auto due = std::ranges::find_if(
        queue_, [tickEndNs](const Queued& q) { return q.timestampNs >= tickEndNs; });
    for (auto it = queue_.begin(); it != due; ++it) {
        std::visit([this](const auto& payload) { apply(payload); }, it->payload);
        const std::uint64_t now = heldMask();
        pressed_ |= now & ~held_;
        released_ |= held_ & ~now;
        held_ = now;
    }
    queue_.erase(queue_.begin(), due);

    ActionState state{.held = held_, .pressed = pressed_, .released = released_, .axes = {}};
    pressed_ = 0;
    released_ = 0;
    const auto actions = map_.actions();
    for (std::size_t i = 0; i < actions.size(); ++i) {
        const ActionSlot slot = map_.slot(i);
        const std::array<float, 2> value = analogValue(actions[i]);
        switch (slot.kind) {
        case ActionKind::Button:
            break;
        case ActionKind::Axis:
            state.axes.at(slot.index) = value[0];
            break;
        case ActionKind::Stick:
            state.axes.at(slot.index) = value[0];
            state.axes.at(slot.index + 1U) = value[1];
            break;
        }
    }
    mouseMotion_ = {};
    return state;
}

std::array<float, 2> ActionMapper::analogValue(const ActionDesc& action) const {
    // Each binding kind contributes a candidate; the largest magnitude wins, and pointer motion
    // adds on top (it is a per-tick delta, not a position).
    std::array<float, 2> value{};
    std::array<float, 2> motion{};
    for (const Binding& binding : action.bindings) {
        if (const auto* b = std::get_if<GamepadAxisBinding>(&binding)) {
            value[0] = larger(value[0], applyResponse(gamepadAxis(b->axis), action.response));
        } else if (const auto* k = std::get_if<KeyAxisBinding>(&binding)) {
            value[0] = larger(value[0], keyAxis(k->negative, k->positive));
        } else if (const auto* g = std::get_if<GamepadStickBinding>(&binding)) {
            value = larger(value, gamepadStick(g->stick, action.response));
        } else if (const auto* s = std::get_if<KeyStickBinding>(&binding)) {
            std::array<float, 2> keys{keyAxis(s->left, s->right), keyAxis(s->down, s->up)};
            const float length = std::hypot(keys[0], keys[1]);
            if (length > 1.0F) {
                keys = {keys[0] / length, keys[1] / length};
            }
            value = larger(value, keys);
        } else if (const auto* m = std::get_if<MouseMotionBinding>(&binding)) {
            motion[0] += static_cast<float>(mouseMotion_[0]) * m->scale;
            motion[1] -= static_cast<float>(mouseMotion_[1]) * m->scale; // Delivered +y down.
        }
    }
    return {value[0] + motion[0], value[1] + motion[1]};
}

float ActionMapper::keyAxis(platform::KeyCode negative, platform::KeyCode positive) const noexcept {
    return (keyDown(positive) ? 1.0F : 0.0F) - (keyDown(negative) ? 1.0F : 0.0F);
}

void ActionMapper::noteKeyboardMouse(bool deliberate) noexcept {
    if (deliberate) {
        glyphSet_ = GlyphSet::KeyboardMouse;
    }
}

void ActionMapper::apply(const platform::WindowEventPayload& payload) {
    using namespace platform;
    std::visit(
        [this]<typename E>(const E& e) {
            if constexpr (std::is_same_v<E, KeyEvent>) {
                keys_.set(static_cast<std::size_t>(e.key), e.pressed && e.key != KeyCode::Unknown);
                noteKeyboardMouse(e.pressed);
            } else if constexpr (std::is_same_v<E, MouseButtonEvent>) {
                mouseButtons_.set(static_cast<std::size_t>(e.button), e.pressed);
                noteKeyboardMouse(e.pressed);
            } else if constexpr (std::is_same_v<E, MouseDeltaEvent>) {
                mouseMotion_[0] += e.dx;
                mouseMotion_[1] += e.dy;
                noteKeyboardMouse(std::hypot(e.dx, e.dy) >= kGlyphPointerPixels);
            } else if constexpr (std::is_same_v<E, MouseMoveEvent>) {
                // Absolute pointer motion matters for glyphs only (menus without pointer lock).
                noteKeyboardMouse(pointer_ &&
                                  std::hypot(e.x - pointer_->at(0), e.y - pointer_->at(1)) >=
                                      kGlyphPointerPixels);
                pointer_ = std::array{e.x, e.y};
            } else if constexpr (std::is_same_v<E, ScrollEvent>) {
                noteKeyboardMouse(true);
            } else if constexpr (std::is_same_v<E, FocusEvent>) {
                if (!e.focused) {
                    keys_.reset(); // The compositor stops sending releases.
                    mouseButtons_.reset();
                }
            } else {
                static_assert(
                    std::is_same_v<E, CloseRequestedEvent> || std::is_same_v<E, ResizeEvent> ||
                        std::is_same_v<E, TextEvent> || std::is_same_v<E, KeyRepeatEvent> ||
                        std::is_same_v<E, TextInputEvent> || std::is_same_v<E, PasteEvent> ||
                        std::is_same_v<E, FileDropEvent> || std::is_same_v<E, PointerLockEvent> ||
                        std::is_same_v<E, DisplayColorChanged>,
                    "handle the new window event");
            }
        },
        payload);
}

void ActionMapper::apply(const platform::GamepadEventPayload& payload) {
    using namespace platform;
    std::visit(
        [this]<typename E>(const E& e) {
            if constexpr (std::is_same_v<E, GamepadConnectedEvent>) {
                pads_.push_back(
                    Pad{.id = e.id, .family = e.info.family, .buttons = {}, .axes = {}});
                return;
            } else if constexpr (std::is_same_v<E, GamepadDisconnectedEvent>) {
                std::erase_if(pads_, [&](const Pad& pad) { return pad.id == e.id; });
                return;
            } else {
                const auto pad = std::ranges::find(pads_, e.id, &Pad::id);
                if (pad == pads_.end()) {
                    return; // Input from a controller this mapper never saw connect.
                }
                bool deliberate = false;
                if constexpr (std::is_same_v<E, GamepadButtonEvent>) {
                    pad->buttons.set(static_cast<std::size_t>(e.button), e.pressed);
                    deliberate = e.pressed;
                } else {
                    static_assert(std::is_same_v<E, GamepadAxisEvent>, "handle the new event");
                    pad->axes.at(static_cast<std::size_t>(e.axis)) = e.value;
                    deliberate = std::fabs(e.value) >= kGlyphAxisThreshold;
                }
                glyphSet_ = deliberate ? glyphSetOf(pad->family) : glyphSet_;
            }
        },
        payload);
}

std::uint64_t ActionMapper::heldMask() const {
    std::uint64_t mask = 0;
    const auto actions = map_.actions();
    for (std::size_t i = 0; i < actions.size(); ++i) {
        const ActionDesc& action = actions[i];
        if (action.kind != ActionKind::Button) {
            continue;
        }
        const bool down = std::ranges::any_of(action.bindings, [&](const Binding& binding) {
            if (const auto* k = std::get_if<KeyBinding>(&binding)) {
                return keyDown(k->key);
            }
            if (const auto* m = std::get_if<MouseButtonBinding>(&binding)) {
                return mouseButtons_.test(static_cast<std::size_t>(m->button));
            }
            if (const auto* g = std::get_if<GamepadButtonBinding>(&binding)) {
                return std::ranges::any_of(pads_, [&](const Pad& pad) {
                    return pad.buttons.test(static_cast<std::size_t>(g->button));
                });
            }
            const auto& axis = std::get<GamepadAxisBinding>(binding); // fits() admits no other.
            return applyResponse(gamepadAxis(axis.axis), action.response) >= action.pressThreshold;
        });
        mask |= down ? std::uint64_t{1} << map_.slot(i).index : 0U;
    }
    return mask;
}

float ActionMapper::gamepadAxis(GamepadAxis axis) const {
    float value = 0.0F;
    for (const Pad& pad : pads_) {
        value = larger(value, pad.axes.at(static_cast<std::size_t>(axis)));
    }
    return value;
}

std::array<float, 2> ActionMapper::gamepadStick(GamepadStick stick,
                                                const AxisResponse& response) const {
    const bool left = stick == GamepadStick::Left;
    const auto x = static_cast<std::size_t>(left ? GamepadAxis::LeftX : GamepadAxis::RightX);
    const auto y = static_cast<std::size_t>(left ? GamepadAxis::LeftY : GamepadAxis::RightY);
    std::array<float, 2> value{};
    for (const Pad& pad : pads_) {
        value = larger(value, applyRadialResponse(pad.axes.at(x), pad.axes.at(y), response));
    }
    return value;
}

bool ActionMapper::keyDown(platform::KeyCode key) const noexcept {
    return key != platform::KeyCode::Unknown && keys_.test(static_cast<std::size_t>(key));
}

const Binding* ActionMapper::promptBinding(std::size_t action) const noexcept {
    const auto device =
        glyphSet_ == GlyphSet::KeyboardMouse ? InputDevice::KeyboardMouse : InputDevice::Gamepad;
    for (const Binding& binding : map_.actions()[action].bindings) {
        if (deviceOf(binding) == device) {
            return &binding;
        }
    }
    return nullptr;
}

} // namespace kagami::runtime
