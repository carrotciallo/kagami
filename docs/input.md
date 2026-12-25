# Input: actions and gamepads

Design notes for Charter §18 (Phase 6). Raw device events are timestamped in `platform`,
mapped to actions in `runtime`, and consumed by the fixed-step tick they belong to. The
per-tick action state is world input, so the replay journal holds the input stream.

## 1. Platform: gamepads (`kagami/platform/gamepad.hpp`)

**Layout.** Every controller is presented with one standard layout, named as in
SDL_GameControllerDB: 21 buttons (`South`/`East`/`West`/`North` face buttons by position,
shoulders, sticks, d-pad, `Back`/`Start`/`Guide`, `Misc1`, four paddles, `Touchpad`) and six
axes. Sticks are in [-1, 1] with +X right and **+Y up** (pushed away from the player); triggers
are in [0, 1]. Values are raw: deadzones belong to the action layer. `GamepadFamily`
(`Xbox`/`PlayStation`/`Nintendo`/`Generic`, from the USB vendor id) drives glyphs.

**Events.** `Gamepads::create()` opens the host backend, and `poll()` appends
`GamepadEvent`s (connected, disconnected, button, axis), each stamped on the
`monotonicNanoseconds()` clock. A connection id is unique per connection in the process: a
replugged controller gets a new id. A connection event comes before the events for the buttons
and axes that are not at rest. After a disconnection, the controller's buttons count as
released.

**Structure.** The OS layer only gathers data. Decoding lives in OS-independent code in
`engine/platform/src`, which tests drive with recorded device data on every host:

| File | Role |
| :--- | :--- |
| `gamepad_mapping.*` | SDL_GameControllerDB parsing and lookup, mapping evaluation, `GamepadHub` (ids, connect/disconnect, state diffs to events), DualSense HID report decoding |
| `gamepad_evdev.*` | `EvdevGamepad`: SDL's evdev input numbering, the kernel gamepad layout fallback, `SYN_REPORT` frames and `SYN_DROPPED` resync |
| `linux/gamepad_linux.cpp` | libudev enumeration and hot-plug monitor, evdev and hidraw I/O |
| `win32/gamepad_xinput.cpp` | XInput polling |

**Mapping table.** The pinned SDL_GameControllerDB (`KAGAMI_GAMECONTROLLERDB`,
`cmake/KagamiDependencies.cmake`) is embedded at build time:
`cmake/KagamiEmbedGamepadDb.cmake` writes the Linux entries as a generated source with one
string literal per line (MSVC limits a single literal to 64 KiB). Only Linux builds embed it,
because XInput reports a fixed layout. Lookup follows SDL: the exact GUID first, then without
the name CRC, then also without the version. Later lines override earlier lines.
Inputs `bN`, `aN`, `+aN`/`-aN` (half axes), `aN~` (inverted) and `hN.M` (hat masks) map to
full-axis or half-axis outputs. Two half outputs of one axis combine (the larger deflection
wins), and a full axis bound to a button presses past half of its positive travel. Lines for
other platforms and SDL's symbolic pseudo-GUID lines (`xinput`, `default`, `hidapi`) are
skipped before they are validated, so the unfiltered database parses. Unknown fields
(`hint:`, `crc:`, `sdk>=:`, `misc2`…) are ignored. A damaged line in the embedded table is a
build defect and asserts.

**Linux.** libudev enumerates the `hidraw` and `input` subsystems and monitors both for
hot-plug. Joysticks are the `event*` nodes that udev tags `ID_INPUT_JOYSTICK=1`. A device is
mapped through the database, or through the kernel gamepad layout
(`Documentation/input/gamepad.rst`) when the database has no entry and the device reports
`BTN_SOUTH`. Anything else is ignored. The backend sets `EVIOCSCLOCKID` to `CLOCK_MONOTONIC`,
so event times share the platform clock, and `plausibleTimestamp` guards them. After
`SYN_DROPPED`, everything up to the next `SYN_REPORT` is discarded and the state is read back
with `EVIOCGKEY`/`EVIOCGABS`. Axes are scaled as SDL scales them, so the center of a symmetric
range is exactly 0.

**DualSense** (054C:0CE6, Edge 0DF2) is read from hidraw: USB report `0x01` (64 bytes), or
Bluetooth report `0x31` (78 bytes) after the calibration feature report `0x05` has been read.
That read switches the controller to full reports. A controller that exposes both evdev and
hidraw nodes is read only through the node that appears first, matched by the HID parent's
syspath. Both decoders yield the same layout. A node the process may not open (permissions) is
skipped with a log line. Without a udev monitor (some containers), devices present at startup
still work, but hot-plug does not.

**Windows.** XInput (`xinput1_4.dll`, then `xinput9_1_0.dll`, loaded at runtime) polls its four
slots. Empty slots are probed once per second, because `XInputGetState` on an empty slot is
slow. **GameInput is tracked debt**: `GameInput.h` ships with the Microsoft GDK / NuGet package,
not with MinGW-w64, and its redistribution terms have not been reviewed. XInput covers
Xbox-protocol controllers only, so DualSense and other HID pads have no Windows path yet.

## 2. Runtime: actions (`kagami/runtime/actions.hpp`)

**Action map.** An `ActionDesc` has a name, a kind and its bindings:

| Kind | State | Bindings |
| :--- | :--- | :--- |
| `Button` | one bit (`held`, `pressed`, `released`) | key, mouse button, gamepad button, gamepad axis (held while its shaped value >= `pressThreshold`) |
| `Axis` | one slot | gamepad axis (shaped), key pair (-1/0/+1) |
| `Stick` | two slots (x, then y up) | gamepad stick (radial response), four keys (diagonals normalized), relative pointer motion × scale |

`ActionMap::create` rejects empty or duplicate names, bindings that do not fit the kind,
invalid responses, and more than 64 button actions or 16 axis slots. When several bindings
are active, the value with the largest magnitude wins. Pointer motion is a per-tick delta, so
it is added on top. Several gamepads are merged the same way: any pad presses a button, and
the strongest axis value wins.

**Response.** `AxisResponse{deadzone, saturation, curve, exponent}`:
`sign(v) · curve((|v| − deadzone) / (saturation − deadzone))`, clamped to [0, 1] before the
curve is applied. `Linear` or `Power` (`t^exponent`). Sticks use a radial response: the
magnitude is shaped and the direction kept, so the stick does not snap to the axes.

**Ticks.** `ActionMapper::push()` queues window and gamepad events. `sample(tickEndNs)` merges
them by timestamp (arrival order breaks ties), applies the ones stamped before the tick end and
returns that tick's `ActionState`. A press and release inside one tick produce `pressed` and
`released` without `held`, so a tap is not lost. Late events (stamped before an already sampled
tick end) count toward the next tick. Losing window focus releases keys and mouse buttons,
because the compositor sends no releases to an unfocused window.

**Glyphs.** `glyphSet()` is the family of the device used last: `KeyboardMouse`, or the
gamepad family (`Xbox`, `PlayStation`, `Nintendo`, `GenericGamepad`). Only deliberate input
switches it: a key or button press, a stick or trigger beyond 0.5, pointer travel of 2 px or
more, or a scroll. Connections, releases and stick drift do not. `promptBinding(action)` returns
the action's first binding of the current family, and `gamepadButtonGlyph(button, set)` labels
it ("A" / "Cross" / "B" for `South`).

## 3. Replay

The game applies `SetActionState{mapper.sample(tickEnd)}` at the tick boundary whenever the
state changes. The world holds it (`World::actions()`) for the ticks that follow:

- It is journaled like every command, so a `.krpl` session records the input stream.
- `stateHash()` covers it after the registry and physics state, and `Snapshot` carries it, so
  rollback and `World::create(snapshot)` restore it.
- It does not bump `revision()`: input is not a scene edit, and renderer history stays valid.
- Validation: axes must be finite, and a pressed action must be held or released in the same
  tick.
- Scripts read it by slot: `kagami.held(slot)`, `pressed`, `released` and `axis`. Slots count from 0, in
  the order of the actions of a kind in the action map; a stick takes two axis slots.

The session format is in data_model.md §6. Gameplay that reads only the world, meaning
its registry and `actions()`, re-derives its commands on replay. The gate below checks this.

## 4. Tests

| ctest | What it covers |
| :--- | :--- |
| `runtime.actions` | Deadzones and curves (scalar and radial), slot mapping, tick assignment (out-of-order, taps, late events, focus loss), glyph switching, map validation, world integration (journal, hash, revision, rollback, snapshot, session round trip) |
| `platform.gamepad` | Database parsing, lookup fallbacks, the embedded table; hot-plug with recorded evdev devices (connect with held state, frames, unplug, replug with a new id, `SYN_DROPPED` resync, non-gamepads rejected); DualSense USB/Bluetooth reports |
| `runtime.input_replay.record` / `.determinism` | A 3600-tick session fed by a recorded evdev gamepad (unplugged and replugged every 20 s) and keyboard taps through `ActionMapper`. Two characters are steered from `World::actions()`. Recording runs in three processes with identical digests; replay runs in three processes, through the full journal and through the action stream alone (gameplay re-derives `SetCharacterInput`), and must match every recorded hash |
| `platform.gamepad.uinput` (label `live`, opt-in) | The real Linux backend with a virtual uinput pad: enumeration, hot-plug, an evdev button event, removal. It needs write access to `/dev/uinput` (exit 77 otherwise). It is opt-in because the device is visible to the whole session |

**Unverified.** Real controllers (no gamepad is attached to the development machine; only
recorded data and uinput ran), DualSense over hidraw on hardware (the feature-report switch and
report layouts follow the public protocol and are tested with constructed reports), hidraw/evdev
de-duplication on hardware, and XInput on Windows. Under Proton the XInput backend was checked by hand
on 2026-12-25 with a virtual uinput pad (Xbox 360 layout): all buttons except Guide, which XInput does
not report, both sticks, triggers and the D-pad arrive with the right index and sign. A pad unplugged
with a button held disconnects, and comes back with a new id.
