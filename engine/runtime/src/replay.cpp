// SPDX-License-Identifier: Apache-2.0
#include "structure.hpp"

#include <kagami/runtime/replay.hpp>

#include <algorithm>
#include <iterator>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <variant>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kSessionMagic = 0x4C50524BU; // "KRPL"
constexpr std::uint32_t kSessionVersion = 23;        // 23: navigation; 22: AudioMix and Music

// --- Leaf values (components use their generated serializers) ---------------------------------

void write(BinaryWriter& out, const Guid& guid) {
    out.u64(guid.high);
    out.u64(guid.low);
}
void read(BinaryReader& in, Guid& guid) {
    guid.high = in.u64();
    guid.low = in.u64();
}
void write(BinaryWriter& out, Entity entity) {
    out.u64(entity.packed());
}
void read(BinaryReader& in, Entity& entity) {
    entity = entityFromPacked(in.u64());
}

template <typename T>
void write(BinaryWriter& out, const std::optional<T>& value) {
    out.u8(value ? 1U : 0U);
    if (value) {
        write(out, *value);
    }
}
template <typename T>
void read(BinaryReader& in, std::optional<T>& value) {
    const std::uint8_t present = in.u8();
    if (present > 1U) {
        in.fail();
    }
    value.reset();
    if (present == 1U) {
        read(in, value.emplace());
    }
}

// --- Commands: a u8 variant index, then the alternative's fields in declaration order -----------

void writeFields(BinaryWriter& out, const SpawnEntity& c) {
    out.string(c.name);
    write(out, c.model);
    write(out, c.light);
    write(out, c.spin);
    write(out, c.rigidBody);
    write(out, c.character);
    write(out, c.script);
    write(out, c.scriptState);
    write(out, c.particleEmitter);
    write(out, c.decal);
    write(out, c.joint);
    write(out, c.animator);
    write(out, c.animationGraph);
    write(out, c.ikTarget);
    write(out, c.footIk);
    write(out, c.virtualCamera);
    write(out, c.cameraRig);
    write(out, c.sequence);
    write(out, c.navBlocker);
    write(out, c.navAgent);
    write(out, c.audioSource);
    write(out, c.persistent);
    write(out, c.transform);
}
void readFields(BinaryReader& in, SpawnEntity& c) {
    c.name = std::string(in.string());
    read(in, c.model);
    read(in, c.light);
    read(in, c.spin);
    read(in, c.rigidBody);
    read(in, c.character);
    read(in, c.script);
    read(in, c.scriptState);
    read(in, c.particleEmitter);
    read(in, c.decal);
    read(in, c.joint);
    read(in, c.animator);
    read(in, c.animationGraph);
    read(in, c.ikTarget);
    read(in, c.footIk);
    read(in, c.virtualCamera);
    read(in, c.cameraRig);
    read(in, c.sequence);
    read(in, c.navBlocker);
    read(in, c.navAgent);
    read(in, c.audioSource);
    read(in, c.persistent);
    read(in, c.transform);
}
void writeFields(BinaryWriter& out, const Box<SpawnEntity>& c) {
    writeFields(out, *c);
}
void readFields(BinaryReader& in, Box<SpawnEntity>& c) {
    readFields(in, *c);
}
void writeFields(BinaryWriter& out, const RemoveEntity& c) {
    write(out, c.entity);
}
void readFields(BinaryReader& in, RemoveEntity& c) {
    read(in, c.entity);
}
void writeFields(BinaryWriter& out, const SetTransform& c) {
    write(out, c.entity);
    write(out, c.transform);
}
void readFields(BinaryReader& in, SetTransform& c) {
    read(in, c.entity);
    read(in, c.transform);
}
void writeFields(BinaryWriter& out, const SetLight& c) {
    write(out, c.entity);
    write(out, c.light);
}
void readFields(BinaryReader& in, SetLight& c) {
    read(in, c.entity);
    read(in, c.light);
}
void writeFields(BinaryWriter& out, const SetCamera& c) {
    write(out, c.camera);
}
void readFields(BinaryReader& in, SetCamera& c) {
    read(in, c.camera);
}
void writeFields(BinaryWriter& out, const SetRigidBody& c) {
    write(out, c.entity);
    write(out, c.body);
}
void readFields(BinaryReader& in, SetRigidBody& c) {
    read(in, c.entity);
    read(in, c.body);
}
void writeFields(BinaryWriter& out, const SetCharacterInput& c) {
    write(out, c.entity);
    write(out, c.input);
}
void readFields(BinaryReader& in, SetCharacterInput& c) {
    read(in, c.entity);
    read(in, c.input);
}
void writeFields(BinaryWriter& out, const SetActionState& c) {
    write(out, c.state);
}
void readFields(BinaryReader& in, SetActionState& c) {
    read(in, c.state);
}

void writeFields(BinaryWriter& out, const SetScript& c) {
    out.string(c.name);
    out.string(c.source);
}
void readFields(BinaryReader& in, SetScript& c) {
    c.name = std::string(in.string());
    c.source = std::string(in.string());
}

void writeFields(BinaryWriter& out, const SetUiValue& command) {
    write(out, command.entity);
    out.u8(static_cast<std::uint8_t>(command.source));
    out.string(command.key);
    out.u8(static_cast<std::uint8_t>(command.value.index()));
    if (const auto* flag = std::get_if<bool>(&command.value)) {
        out.u8(*flag ? 1U : 0U);
    } else if (const auto* number = std::get_if<float>(&command.value)) {
        out.f32(*number);
    } else if (const auto* text = std::get_if<std::string>(&command.value)) {
        out.string(*text);
    }
}

void readFields(BinaryReader& in, SetUiValue& command) {
    read(in, command.entity);
    const auto source = in.u8();
    if (source > static_cast<std::uint8_t>(UiBindingSource::Luau)) {
        in.fail();
        return;
    }
    command.source = static_cast<UiBindingSource>(source);
    command.key = in.string();
    switch (in.u8()) {
    case 0:
        command.value = std::monostate{};
        break;
    case 1: {
        const auto flag = in.u8();
        if (flag > 1U) {
            in.fail();
        }
        command.value = flag != 0;
        break;
    }
    case 2:
        command.value = in.f32();
        break;
    case 3:
        command.value = std::string(in.string());
        break;
    default:
        in.fail();
        break;
    }
}

void writeFields(BinaryWriter& out, const CallUiScript& command) {
    write(out, command.entity);
    out.string(command.function);
}

void readFields(BinaryReader& in, CallUiScript& command) {
    read(in, command.entity);
    command.function = in.string();
}

void writeFields(BinaryWriter& out, const SetJoint& c) {
    write(out, c.entity);
    write(out, c.joint);
}
void readFields(BinaryReader& in, SetJoint& c) {
    read(in, c.entity);
    read(in, c.joint);
}

void writeFields(BinaryWriter& out, const SetCharacter& c) {
    write(out, c.entity);
    write(out, c.character);
}
void readFields(BinaryReader& in, SetCharacter& c) {
    read(in, c.entity);
    read(in, c.character);
}

void writeFields(BinaryWriter& out, const SetAnimator& c) {
    write(out, c.entity);
    write(out, c.animator);
}
void readFields(BinaryReader& in, SetAnimator& c) {
    read(in, c.entity);
    read(in, c.animator);
}

void writeFields(BinaryWriter& out, const SetAnimationGraph& c) {
    write(out, c.entity);
    write(out, c.graph);
}
void readFields(BinaryReader& in, SetAnimationGraph& c) {
    read(in, c.entity);
    read(in, c.graph);
}

void writeFields(BinaryWriter& out, const SetIkTarget& c) {
    write(out, c.entity);
    write(out, c.target);
}
void readFields(BinaryReader& in, SetIkTarget& c) {
    read(in, c.entity);
    read(in, c.target);
}

void writeFields(BinaryWriter& out, const SetFootIk& c) {
    write(out, c.entity);
    write(out, c.feet);
}
void readFields(BinaryReader& in, SetFootIk& c) {
    read(in, c.entity);
    read(in, c.feet);
}

void writeFields(BinaryWriter& out, const SetVirtualCamera& c) {
    write(out, c.entity);
    write(out, c.camera);
}
void readFields(BinaryReader& in, SetVirtualCamera& c) {
    read(in, c.entity);
    read(in, c.camera);
}

void writeFields(BinaryWriter& out, const SetCameraRig& c) {
    write(out, c.entity);
    write(out, c.rig);
}
void readFields(BinaryReader& in, SetCameraRig& c) {
    read(in, c.entity);
    read(in, c.rig);
}

void writeFields(BinaryWriter& out, const SetSequence& c) {
    write(out, c.entity);
    write(out, c.sequence);
}
void readFields(BinaryReader& in, SetSequence& c) {
    read(in, c.entity);
    read(in, c.sequence);
}

void writeFields(BinaryWriter& out, const SetNavBlocker& c) {
    write(out, c.entity);
    write(out, c.blocker);
}
void readFields(BinaryReader& in, SetNavBlocker& c) {
    read(in, c.entity);
    read(in, c.blocker);
}

void writeFields(BinaryWriter& out, const SetNavAgent& c) {
    write(out, c.entity);
    write(out, c.agent);
}
void readFields(BinaryReader& in, SetNavAgent& c) {
    read(in, c.entity);
    read(in, c.agent);
}

void writeFields(BinaryWriter& out, const SetNavigation& c) {
    write(out, c.navigation);
}
void readFields(BinaryReader& in, SetNavigation& c) {
    read(in, c.navigation);
}

void writeFields(BinaryWriter& out, const SetAudioSource& c) {
    write(out, c.entity);
    write(out, c.source);
}
void readFields(BinaryReader& in, SetAudioSource& c) {
    read(in, c.entity);
    read(in, c.source);
}

void writeFields(BinaryWriter& out, const SetAudioMix& c) {
    write(out, c.mix);
}
void readFields(BinaryReader& in, SetAudioMix& c) {
    read(in, c.mix);
}

void writeFields(BinaryWriter& out, const SetMusic& c) {
    write(out, c.asset);
    out.string(c.state);
}
void readFields(BinaryReader& in, SetMusic& c) {
    read(in, c.asset);
    c.state = in.string();
}

void writeFields(BinaryWriter& out, const SpawnPrefab& c) {
    write(out, c.prefab);
    write(out, Transform{.position = c.position, .rotation = c.rotation});
    out.string(c.name);
    write(out, c.state);
}
void readFields(BinaryReader& in, SpawnPrefab& c) {
    read(in, c.prefab);
    Transform place;
    read(in, place);
    c.position = place.position;
    c.rotation = place.rotation;
    c.name = in.string();
    read(in, c.state);
}

void writeFields(BinaryWriter& out, const SendMessage& c) {
    write(out, c.entity);
    out.string(c.name);
    out.f64(c.value);
    out.f64(c.delay);
}
void readFields(BinaryReader& in, SendMessage& c) {
    read(in, c.entity);
    c.name = in.string();
    c.value = in.f64();
    c.delay = in.f64();
}

void write(BinaryWriter& out, std::uint32_t value) {
    out.u32(value);
}
void read(BinaryReader& in, std::uint32_t& value) {
    value = in.u32();
}
void write(BinaryWriter& out, const SavedEntity& saved) {
    out.u32(saved.key);
    write(out, saved.transform);
    write(out, saved.state);
}
void read(BinaryReader& in, SavedEntity& saved) {
    saved.key = in.u32();
    read(in, saved.transform);
    read(in, saved.state);
}

/// A `u32` count, then the elements.
template <typename T>
void writeList(BinaryWriter& out, const std::vector<T>& list) {
    out.u32(static_cast<std::uint32_t>(list.size()));
    for (const T& element : list) {
        write(out, element);
    }
}
template <typename T>
void readList(BinaryReader& in, std::vector<T>& list) {
    const std::uint32_t count = in.u32();
    for (std::uint32_t i = 0; i < count && in.ok(); ++i) {
        read(in, list.emplace_back());
    }
}

void writeFields(BinaryWriter& out, const LoadLevel& c) {
    write(out, c.scene);
    writeList(out, c.keep);
}
void readFields(BinaryReader& in, LoadLevel& c) {
    read(in, c.scene);
    readList(in, c.keep);
}

void writeFields(BinaryWriter& out, const RestoreState& c) {
    write(out, c.state.level);
    writeList(out, c.state.entities);
    writeList(out, c.state.removed);
}
void readFields(BinaryReader& in, RestoreState& c) {
    read(in, c.state.level);
    readList(in, c.state.entities);
    readList(in, c.state.removed);
}

void write(BinaryWriter& out, const Command& command) {
    out.u8(static_cast<std::uint8_t>(command.index()));
    std::visit([&out](const auto& c) { writeFields(out, c); }, command);
}

/// Default-constructs alternative `index` (in range) and reads its fields.
template <std::size_t... I>
Command readAlternative(BinaryReader& in, std::size_t index,
                        std::index_sequence<I...> /*alternatives*/) {
    Command command;
    ((index == I ? (command.emplace<I>(), readFields(in, std::get<I>(command)), 0) : 0), ...);
    return command;
}

void read(BinaryReader& in, Command& command) {
    constexpr std::size_t kAlternatives = std::variant_size_v<Command>;
    const std::uint8_t index = in.u8();
    if (index >= kAlternatives) {
        in.fail();
        return;
    }
    command = readAlternative(in, index, std::make_index_sequence<kAlternatives>{});
}

} // namespace

std::vector<std::byte> writeSession(const Session& session) {
    BinaryWriter out;
    out.u32(kSessionMagic);
    out.u32(kSessionVersion);
    out.u64(session.start.tick);
    session.start.registry.writeCanonical(out);
    out.u64(session.start.scripts.size());
    for (const ScriptSource& script : session.start.scripts) {
        out.string(script.name);
        out.string(script.source);
    }
    out.u64(session.start.physics.size());
    out.bytes(session.start.physics);
    out.u64(session.start.assets.size());
    for (const AssetVersion& asset : session.start.assets) {
        out.u64(asset.guid.high);
        out.u64(asset.guid.low);
        out.u64(asset.hash.high);
        out.u64(asset.hash.low);
    }
    write(out, session.start.actions);
    out.u64(session.start.messages.size());
    for (const Message& message : session.start.messages) {
        write(out, message);
    }
    // Only the entries after the start snapshot: a read session's start counts no transactions.
    const auto suffix = std::ranges::find_if(session.journal, [&](const JournalEntry& entry) {
        return entry.transaction > session.start.transactions;
    });
    out.u64(static_cast<std::uint64_t>(std::distance(suffix, session.journal.end())));
    for (const JournalEntry& entry : std::ranges::subrange(suffix, session.journal.end())) {
        out.u64(entry.tick);
        out.u64(entry.transaction);
        write(out, entry.command);
    }
    out.u64(session.hashes.size());
    for (const std::uint64_t hash : session.hashes) {
        out.u64(hash);
    }
    return out.take();
}

Result<Session> readSession(std::span<const std::byte> bytes) {
    const auto malformed = [] {
        return makeError(ErrorCode::InvalidArgument, "malformed replay session");
    };
    BinaryReader in(bytes);
    if (in.u32() != kSessionMagic || in.u32() != kSessionVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a replay session of this version (re-record it)");
    }
    Session session;
    session.start.tick = in.u64();
    auto registry = Registry::readCanonical(in);
    if (!registry) {
        return std::unexpected(registry.error());
    }
    session.start.registry = std::move(*registry);
    // A script takes at least 8 bytes (two string lengths); World::create validates them.
    const std::uint64_t scripts = in.u64();
    if (!in.ok() || scripts > in.remaining() / 8) {
        return malformed();
    }
    for (std::uint64_t i = 0; i < scripts; ++i) {
        ScriptSource& script = session.start.scripts.emplace_back();
        script.name = std::string(in.string());
        script.source = std::string(in.string());
    }
    const std::span<const std::byte> physics = in.bytes(in.u64());
    session.start.physics.assign(physics.begin(), physics.end());
    const std::uint64_t assets = in.u64();
    if (!in.ok() || assets > in.remaining() / 32) {
        return malformed();
    }
    session.start.assets.resize(assets);
    for (AssetVersion& asset : session.start.assets) {
        asset.guid.high = in.u64();
        asset.guid.low = in.u64();
        asset.hash.high = in.u64();
        asset.hash.low = in.u64();
    }
    read(in, session.start.actions);
    const std::uint64_t messages = in.u64();
    if (!in.ok() || messages > kMaxMessages) {
        return malformed();
    }
    session.start.messages.resize(messages);
    for (Message& message : session.start.messages) {
        read(in, message);
    }

    // Counts are bounded by the bytes left (an entry takes at least 25: tick, transaction,
    // command index and an entity). The reservation is capped too: an entry is much larger in
    // memory than on disk.
    const std::uint64_t entries = in.u64();
    if (!in.ok() || entries > in.remaining() / 25) {
        return malformed();
    }
    session.journal.reserve(std::min<std::uint64_t>(entries, 4096));
    std::uint64_t previous = session.start.tick;
    std::uint64_t previousTransaction = session.start.transactions + 1;
    for (std::uint64_t i = 0; i < entries && in.ok(); ++i) {
        JournalEntry& entry = session.journal.emplace_back();
        entry.tick = in.u64();
        entry.transaction = in.u64();
        // Replay applies entries in order from the start tick, and the file holds only the
        // transactions committed after the start: any other order or number is damage.
        if (entry.tick < previous || entry.transaction < previousTransaction) {
            in.fail();
        }
        previous = entry.tick;
        previousTransaction = entry.transaction;
        read(in, entry.command);
    }
    const std::uint64_t hashes = in.u64();
    if (!in.ok() || hashes != in.remaining() / 8 || in.remaining() % 8 != 0) {
        return malformed();
    }
    session.hashes.reserve(hashes);
    for (std::uint64_t i = 0; i < hashes; ++i) {
        session.hashes.push_back(in.u64());
    }
    return session;
}

} // namespace kagami::runtime
