// SPDX-License-Identifier: Apache-2.0
// Phase 6 gamepad replay gate (docs/input.md): `record <file> <ticks>` scripts raw input (a
// recorded evdev gamepad, unplugged and replugged mid-session, plus keyboard events), maps it to
// actions with ActionMapper, feeds the per-tick ActionState to the world with SetActionState,
// and lets a small gameplay function steer two characters from the world's action state.
// `replay <file>` replays the session twice: the full journal through World::replay, and the
// action stream alone (gameplay re-derives every SetCharacterInput). Both must reproduce every
// recorded hash; it prints a digest, which ctest compares across three processes.
#include "gamepad_evdev.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/core/random.hpp>
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace runtime = kagami::runtime;
namespace platform = kagami::platform;
namespace detail = kagami::platform::detail;
using runtime::World;

namespace {

[[noreturn]] void die(std::string_view message) {
    static_cast<void>(std::fputs(std::format("input_replay_probe: {}\n", message).c_str(), stderr));
    std::exit(1); // NOLINT(concurrency-mt-unsafe): single-threaded.
}

template <typename T>
T must(kagami::Result<T> result, std::string_view what) {
    if (!result) {
        die(std::string(what) + ": " + result.error().message);
    }
    return std::move(*result);
}

constexpr std::uint64_t kStartNs = 5'000'000'000;
/// End of tick `tick` on the input clock (60 Hz, integer nanoseconds).
std::uint64_t tickEndNs(std::uint64_t tick) {
    return kStartNs + ((tick + 1) * 1'000'000'000U / World::kTicksPerSecond);
}

runtime::ActionMap actionMap() {
    using runtime::ActionDesc;
    using runtime::ActionKind;
    std::vector<ActionDesc> actions;
    actions.push_back(ActionDesc{
        .name = "Move",
        .kind = ActionKind::Stick,
        .bindings = {runtime::GamepadStickBinding{runtime::GamepadStick::Left},
                     runtime::KeyStickBinding{}},
        .response = {.deadzone = 0.2F, .curve = runtime::ResponseCurve::Power, .exponent = 1.5F}});
    actions.push_back(
        ActionDesc{.name = "Jump",
                   .bindings = {runtime::GamepadButtonBinding{platform::GamepadButton::South},
                                runtime::KeyBinding{platform::KeyCode::Space}}});
    actions.push_back(ActionDesc{
        .name = "Throttle",
        .kind = ActionKind::Axis,
        .bindings = {runtime::GamepadAxisBinding{platform::GamepadAxis::RightTrigger},
                     runtime::KeyAxisBinding{platform::KeyCode::Q, platform::KeyCode::E}},
        .response = {.deadzone = 0.05F}});
    return must(runtime::ActionMap::create(std::move(actions)), "ActionMap::create");
}

/// Gameplay: steers the "player" with Move/Jump and the "rider" with Throttle. Reads only the
/// world (its registry and action state), so a replay of the action stream re-derives it.
runtime::ActionSlot slotOf(const runtime::ActionMap& map, std::string_view name) {
    const auto action = map.find(name);
    if (!action) {
        die(std::format("no action '{}'", name));
    }
    return map.slot(*action);
}

void gameplay(World& world) {
    static const runtime::ActionMap kMap = actionMap();
    const runtime::ActionState& actions = world.actions();
    const runtime::ActionSlot move = slotOf(kMap, "Move");
    const runtime::ActionSlot jump = slotOf(kMap, "Jump");
    const runtime::ActionSlot throttle = slotOf(kMap, "Throttle");
    for (const runtime::Entity entity : world.registry().entities()) {
        const std::string_view name = runtime::nameOf(world.registry(), entity);
        runtime::CharacterInput input;
        if (name == "player") {
            input.velocity = {actions.axes.at(move.index) * 4.0F, 0.0F,
                              -actions.axes.at(move.index + 1U) * 4.0F};
            input.jumpSpeed = runtime::pressed(actions, jump) ? 5.0F : 0.0F;
        } else if (name == "rider") {
            input.velocity = {actions.axes.at(throttle.index) * 3.0F, 0.0F, 0.0F};
        } else {
            continue;
        }
        const auto* current = world.registry().get<runtime::CharacterInput>(entity);
        if (current == nullptr || current->velocity.x != input.velocity.x ||
            current->velocity.z != input.velocity.z || current->jumpSpeed != input.jumpSpeed) {
            static_cast<void>(
                must(world.apply(runtime::SetCharacterInput{.entity = entity, .input = input}),
                     "SetCharacterInput"));
        }
    }
}

void build(World& world) {
    const auto spawn = [&](const runtime::SpawnEntity& spawnEntity) {
        static_cast<void>(must(world.apply(spawnEntity), "SpawnEntity"));
    };
    spawn({.name = "ground",
           .rigidBody = runtime::RigidBody{.motion = runtime::MotionType::Static,
                                           .halfExtents = {20.0F, 0.5F, 20.0F}},
           .transform = {.position = {0.0, -0.5, 0.0}}});
    for (int i = 0; i < 6; ++i) {
        spawn({.name = "crate",
               .rigidBody = runtime::RigidBody{.halfExtents = {0.3F, 0.3F, 0.3F}},
               .transform = {.position = {-3.0 + i, 0.3, -2.0}}});
    }
    spawn({.name = "player", .character = runtime::Character{}, .transform = {}});
    spawn({.name = "rider",
           .character = runtime::Character{},
           .transform = {.position = {0.0, 0.0, 4.0}}});
}

/// Raw device input: an evdev gamepad replayed from recorded records, and keyboard events.
class InputScript {
public:
    void events(std::uint64_t tick, runtime::ActionMapper& mapper) {
        const std::uint64_t begin = tick == 0 ? kStartNs : tickEndNs(tick - 1);
        const std::uint64_t span = tickEndNs(tick) - begin;
        const auto at = [&](std::uint32_t part) { return begin + (span * part / 8U); };
        if (tick % 1200 == 0) {
            plug(at(0)); // Replugged every 20 s: a new connection id each time.
        } else if (tick % 1200 == 1100) {
            hub_.disconnect(kKey, at(1), out_);
            pad_.reset();
        }
        if (pad_ && tick % 3 == 0) {
            frame(at(1 + rng_.nextBounded(6)));
        }
        if (tick % 97 == 13) {
            key(platform::KeyCode::D, true, at(2));
        }
        if (tick % 97 == 40) {
            key(platform::KeyCode::D, false, at(5));
            key(platform::KeyCode::Space, true, at(5));
            key(platform::KeyCode::Space, false, at(6)); // A tap inside one tick.
        }
        for (const platform::GamepadEvent& event : out_) {
            mapper.push(event);
        }
        for (const platform::WindowEvent& event : keyboard_) {
            mapper.push(event);
        }
        out_.clear();
        keyboard_.clear();
    }

private:
    static constexpr std::uint64_t kKey = 42;

    void plug(std::uint64_t timestampNs) {
        const detail::EvdevDeviceDesc desc{
            .name = "Kagami Recorded Pad",
            .bus = 0x03,
            .vendor = 0x045E,
            .product = 0x7777,
            .version = 0x0101,
            .keys = {0x130, 0x131, 0x133, 0x134, 0x136, 0x137, 0x13A, 0x13B, 0x13C, 0x13D, 0x13E},
            .pressed = {},
            .axes = {{0x00, 0, -32768, 32767},
                     {0x01, 0, -32768, 32767},
                     {0x02, 0, 0, 1023},
                     {0x03, 0, -32768, 32767},
                     {0x04, 0, -32768, 32767},
                     {0x05, 0, 0, 1023},
                     {0x10, 0, -1, 1},
                     {0x11, 0, -1, 1}}};
        pad_ = detail::EvdevGamepad::create(desc, detail::MappingDb{});
        if (!pad_) {
            die("recorded pad rejected");
        }
        hub_.connect(kKey, pad_->info(), pad_->state(), timestampNs, out_);
    }

    /// One evdev frame: some of stick, trigger and button changes, then SYN_REPORT.
    void frame(std::uint64_t timestampNs) {
        if (!pad_) {
            return;
        }
        const auto value = [&](std::int32_t lo, std::int32_t hi) {
            return lo + static_cast<std::int32_t>(
                            rng_.nextBounded(static_cast<std::uint32_t>(hi - lo + 1)));
        };
        const std::uint32_t mask = rng_.nextBounded(16);
        if ((mask & 1U) != 0) {
            feed(detail::evdev::kEvAbs, 0x00, value(-32768, 32767));
            feed(detail::evdev::kEvAbs, 0x01, value(-32768, 32767));
        }
        if ((mask & 2U) != 0) {
            feed(detail::evdev::kEvAbs, 0x05, value(0, 1023));
        }
        if ((mask & 4U) != 0) {
            feed(detail::evdev::kEvKey, 0x130, static_cast<std::int32_t>(rng_.nextBounded(2)));
        }
        if ((mask & 8U) != 0) {
            feed(detail::evdev::kEvAbs, 0x00, 0); // Back to center on X.
        }
        if (!pad_ || pad_->feed({detail::evdev::kEvSyn, detail::evdev::kSynReport, 0}) !=
                         detail::EvdevGamepad::Step::Frame) {
            die("recorded frame did not end");
        }
        hub_.update(kKey, pad_->state(), timestampNs, out_);
    }

    void feed(std::uint16_t type, std::uint16_t code, std::int32_t value) {
        if (pad_) {
            static_cast<void>(pad_->feed({type, code, value}));
        }
    }

    void key(platform::KeyCode code, bool down, std::uint64_t timestampNs) {
        keyboard_.push_back({timestampNs, platform::KeyEvent{.key = code, .pressed = down}});
    }

    kagami::Pcg32 rng_{2026, 6};
    detail::GamepadHub hub_;
    std::optional<detail::EvdevGamepad> pad_;
    std::vector<platform::GamepadEvent> out_;
    std::vector<platform::WindowEvent> keyboard_;
};

void printDigest(std::span<const std::uint64_t> hashes, std::uint64_t inputs) {
    const std::string line =
        std::format("ticks={} inputs={} digest={:016x} last={:016x}\n", hashes.size(), inputs,
                    kagami::hash64(std::as_bytes(hashes)), hashes.back());
    static_cast<void>(std::fputs(line.c_str(), stdout));
}

std::uint64_t countInputs(const std::vector<runtime::JournalEntry>& journal) {
    std::uint64_t count = 0;
    for (const runtime::JournalEntry& entry : journal) {
        count += std::holds_alternative<runtime::SetActionState>(entry.command) ? 1U : 0U;
    }
    return count;
}

int record(const std::string& path, std::uint64_t ticks) {
    World world = must(World::create(runtime::Registry{}), "World::create");
    world.setJournaling(true);
    runtime::Session session{.start = world.snapshot()};
    runtime::ActionMapper mapper(actionMap());
    InputScript script;
    build(world);
    for (std::uint64_t tick = 0; tick < ticks; ++tick) {
        script.events(tick, mapper);
        const runtime::ActionState state = mapper.sample(tickEndNs(tick));
        if (state != world.actions()) {
            static_cast<void>(must(world.apply(runtime::SetActionState{state}), "SetActionState"));
        }
        gameplay(world);
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    session.journal = world.journal();
    const std::vector<std::byte> bytes = runtime::writeSession(session);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), // NOLINT: byte buffer to ostream
               static_cast<std::streamsize>(bytes.size()));
    if (!file) {
        die("cannot write " + path);
    }
    printDigest(session.hashes, countInputs(session.journal));
    return 0;
}

/// Replays from the start snapshot with the journal's action input and scene commands, while
/// gameplay re-derives the character input from the action state.
std::vector<std::uint64_t> replayActions(const runtime::Session& session) {
    World world = must(World::create(session.start), "World::create(snapshot)");
    std::vector<std::uint64_t> hashes;
    auto next = session.journal.begin();
    for (std::size_t i = 0; i < session.hashes.size(); ++i) {
        for (; next != session.journal.end() && next->tick == world.tickIndex(); ++next) {
            if (!std::holds_alternative<runtime::SetCharacterInput>(next->command)) {
                static_cast<void>(must(world.apply(next->command), "journal command"));
            }
        }
        gameplay(world);
        world.tick();
        hashes.push_back(world.stateHash());
    }
    return hashes;
}

void compare(std::span<const std::uint64_t> replayed, const runtime::Session& session,
             std::string_view what) {
    for (std::size_t i = 0; i < replayed.size(); ++i) {
        if (replayed[i] != session.hashes[i]) {
            die(std::format("{}: tick {}: replayed hash {:016x} != recorded {:016x}", what, i,
                            replayed[i], session.hashes[i]));
        }
    }
}

int replay(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    const std::vector<char> text{std::istreambuf_iterator<char>(file), {}};
    if (text.empty()) {
        die("cannot read " + path);
    }
    const runtime::Session session =
        must(runtime::readSession(std::as_bytes(std::span(text))), "readSession");
    if (session.hashes.empty() || countInputs(session.journal) == 0) {
        die("session has no ticks or no action input");
    }
    const std::vector<std::uint64_t> journal =
        must(World::replay(session.start, session.journal, session.hashes.size()), "World::replay");
    compare(journal, session, "journal replay");
    const std::vector<std::uint64_t> actions = replayActions(session);
    compare(actions, session, "action-stream replay");
    printDigest(actions, countInputs(session.journal));
    return 0;
}

int run(std::span<const std::string_view> args) {
    if (args.size() == 3 && args[0] == "record") {
        const std::uint64_t ticks = std::stoull(std::string(args[2]));
        if (ticks == 0) {
            die("record needs at least one tick");
        }
        return record(std::string(args[1]), ticks);
    }
    if (args.size() == 2 && args[0] == "replay") {
        return replay(std::string(args[1]));
    }
    static_cast<void>(
        std::fputs("usage: input_replay_probe record <file> <ticks> | replay <file>\n", stderr));
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    // The standard library may throw (bad tick count, allocation); this tool reports and exits.
    try {
        const std::vector<std::string_view> args(argv + 1, argv + argc); // NOLINT: argv bounds
        return run(args);
    } catch (const std::exception& error) {
        static_cast<void>(std::fputs(error.what(), stderr)); // Best effort while failing.
        return 1;
    }
}
