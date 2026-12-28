// SPDX-License-Identifier: Apache-2.0
#include "structure.hpp"

#include <kagami/runtime/replay.hpp>

#include <algorithm>
#include <iterator>
#include <optional>
#include <ranges>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kSessionMagic = 0x4C50524BU; // "KRPL"
constexpr std::uint32_t kSessionVersion = 27;        // 27: EditScene; 26: Flurry

// --- Leaf values (components use their generated serializers) ---------------------------------

void write(BinaryWriter& out, const Guid& guid) {
    out.guid(guid);
}
void read(BinaryReader& in, Guid& guid) {
    guid = in.guid();
}
void write(BinaryWriter& out, Entity entity) {
    out.u64(entity.packed());
}
void read(BinaryReader& in, Entity& entity) {
    entity = entityFromPacked(in.u64());
}
void write(BinaryWriter& out, std::uint32_t value) {
    out.u32(value);
}
void read(BinaryReader& in, std::uint32_t& value) {
    value = in.u32();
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

/// A value of the type that `types` has at `id`, by its generated serializer.
void writeValue(BinaryWriter& out, std::span<const reflect::TypeOps> types, std::uint32_t id,
                const std::vector<std::byte>& value) {
    out.u32(id);
    out.u8(value.empty() ? 0U : 1U);
    if (!value.empty()) {
        types[id].write(out, value.data());
    }
}
void readValue(BinaryReader& in, std::span<const reflect::TypeOps> types, std::uint32_t& id,
               std::vector<std::byte>& value) {
    id = in.u32();
    const std::uint8_t present = in.u8();
    if (id >= types.size() || present > 1U) {
        in.fail();
        return;
    }
    if (present == 1U) {
        // Schema structs are trivially copyable and need at most the alignment of operator new.
        value.resize(types[id].info->size);
        types[id].construct(value.data());
        types[id].read(in, value.data());
    }
}
void write(BinaryWriter& out, const ComponentEdit& edit) {
    write(out, edit.entity);
    writeValue(out, kComponents, edit.component, edit.value);
}
void read(BinaryReader& in, ComponentEdit& edit) {
    read(in, edit.entity);
    readValue(in, kComponents, edit.component, edit.value);
}
void write(BinaryWriter& out, const ResourceEdit& edit) {
    writeValue(out, kResources, edit.resource, edit.value);
}
void read(BinaryReader& in, ResourceEdit& edit) {
    readValue(in, kResources, edit.resource, edit.value);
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

// --- Commands: a u8 variant index, then the alternative's fields in declaration order -----------

struct CommandWriter {
    BinaryWriter* out = nullptr;
    static constexpr bool kWriting = true;

    template <typename T>
    void operator()(const T& value) const {
        write(*out, value);
    }
    void operator()(const std::string& value) const { out->string(value); }
    void operator()(double value) const { out->f64(value); }
    template <typename T>
    void operator()(const std::vector<T>& list) const {
        writeList(*out, list);
    }
    template <typename... Ts>
    void each(const Ts&... values) const {
        ((*this)(values), ...);
    }
};

struct CommandReader {
    BinaryReader* in = nullptr;
    static constexpr bool kWriting = false;

    template <typename T>
    void operator()(T& value) const {
        read(*in, value);
    }
    void operator()(std::string& value) const { value = std::string(in->string()); }
    void operator()(double& value) const { value = in->f64(); }
    template <typename T>
    void operator()(std::vector<T>& list) const {
        readList(*in, list);
    }
    template <typename... Ts>
    void each(Ts&... values) const {
        ((*this)(values), ...);
    }
};

void transferUiValue(const CommandWriter& ar, const SetUiValue& command) {
    ar.each(command.entity);
    ar.out->u8(static_cast<std::uint8_t>(command.source));
    ar.out->string(command.key);
    ar.out->u8(static_cast<std::uint8_t>(command.value.index()));
    if (const auto* flag = std::get_if<bool>(&command.value)) {
        ar.out->u8(*flag ? 1U : 0U);
    } else if (const auto* number = std::get_if<float>(&command.value)) {
        ar.out->f32(*number);
    } else if (const auto* text = std::get_if<std::string>(&command.value)) {
        ar.out->string(*text);
    }
}

void transferUiValue(const CommandReader& ar, SetUiValue& command) {
    ar.each(command.entity);
    const auto source = ar.in->u8();
    if (source > static_cast<std::uint8_t>(UiBindingSource::Luau)) {
        ar.in->fail();
        return;
    }
    command.source = static_cast<UiBindingSource>(source);
    command.key = ar.in->string();
    switch (ar.in->u8()) {
    case 0:
        command.value = std::monostate{};
        break;
    case 1: {
        const auto flag = ar.in->u8();
        if (flag > 1U) {
            ar.in->fail();
        }
        command.value = flag != 0;
        break;
    }
    case 2:
        command.value = ar.in->f32();
        break;
    case 3:
        command.value = std::string(ar.in->string());
        break;
    default:
        ar.in->fail();
        break;
    }
}

template <typename T>
struct CommandCodec;

template <>
struct CommandCodec<SpawnEntity> {
    static void visit(const auto& ar, auto& c) {
        ar.each(c.name, c.model, c.light, c.spin, c.rigidBody, c.character, c.script, c.scriptState,
                c.particleEmitter, c.decal, c.joint, c.animator, c.animationGraph, c.ikTarget,
                c.footIk, c.virtualCamera, c.cameraRig, c.sequence, c.navBlocker, c.navAgent,
                c.audioSource, c.persistent, c.mirror, c.fogVolume, c.flurry, c.transform);
    }
};
template <>
struct CommandCodec<Box<SpawnEntity>> {
    static void visit(const auto& ar, auto& c) { CommandCodec<SpawnEntity>::visit(ar, *c); }
};
template <>
struct CommandCodec<RemoveEntity> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity); }
};
template <>
struct CommandCodec<SetTransform> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.transform); }
};
template <>
struct CommandCodec<SetLight> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.light); }
};
template <>
struct CommandCodec<SetCamera> {
    static void visit(const auto& ar, auto& c) { ar.each(c.camera); }
};
template <>
struct CommandCodec<SetRigidBody> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.body); }
};
template <>
struct CommandCodec<SetCharacterInput> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.input); }
};
template <>
struct CommandCodec<SetActionState> {
    static void visit(const auto& ar, auto& c) { ar.each(c.state); }
};
template <>
struct CommandCodec<SetScript> {
    static void visit(const auto& ar, auto& c) { ar.each(c.name, c.source); }
};
template <>
struct CommandCodec<SetUiValue> {
    static void visit(const auto& ar, auto& c) { transferUiValue(ar, c); }
};
template <>
struct CommandCodec<CallUiScript> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.function); }
};
template <>
struct CommandCodec<SetJoint> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.joint); }
};
template <>
struct CommandCodec<SetCharacter> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.character); }
};
template <>
struct CommandCodec<SetAnimator> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.animator); }
};
template <>
struct CommandCodec<SetAnimationGraph> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.graph); }
};
template <>
struct CommandCodec<SetIkTarget> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.target); }
};
template <>
struct CommandCodec<SetFootIk> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.feet); }
};
template <>
struct CommandCodec<SetVirtualCamera> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.camera); }
};
template <>
struct CommandCodec<SetCameraRig> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.rig); }
};
template <>
struct CommandCodec<SetSequence> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.sequence); }
};
template <>
struct CommandCodec<SetNavBlocker> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.blocker); }
};
template <>
struct CommandCodec<SetNavAgent> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.agent); }
};
template <>
struct CommandCodec<SetNavigation> {
    static void visit(const auto& ar, auto& c) { ar.each(c.navigation); }
};
template <>
struct CommandCodec<SetAudioSource> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.source); }
};
template <>
struct CommandCodec<SetAudioMix> {
    static void visit(const auto& ar, auto& c) { ar.each(c.mix); }
};
template <>
struct CommandCodec<SetMusic> {
    static void visit(const auto& ar, auto& c) { ar.each(c.asset, c.state); }
};
template <>
struct CommandCodec<SpawnPrefab> {
    static void visit(const auto& ar, auto& c) {
        if constexpr (std::remove_cvref_t<decltype(ar)>::kWriting) {
            ar.each(c.prefab, Transform{.position = c.position, .rotation = c.rotation}, c.name,
                    c.state);
        } else {
            Transform place;
            ar.each(c.prefab, place, c.name, c.state);
            c.position = place.position;
            c.rotation = place.rotation;
        }
    }
};
template <>
struct CommandCodec<SendMessage> {
    static void visit(const auto& ar, auto& c) { ar.each(c.entity, c.name, c.value, c.delay); }
};
template <>
struct CommandCodec<LoadLevel> {
    static void visit(const auto& ar, auto& c) { ar.each(c.scene, c.keep); }
};
template <>
struct CommandCodec<RestoreState> {
    static void visit(const auto& ar, auto& c) {
        ar.each(c.state.level, c.state.entities, c.state.removed);
    }
};
template <>
struct CommandCodec<EditScene> {
    static void visit(const auto& ar, auto& c) {
        ar.each(c.created, c.components, c.resources, c.removed);
    }
};

template <typename Ar, typename Cmd>
void transferFields(const Ar& ar, Cmd& c) {
    CommandCodec<std::remove_cv_t<Cmd>>::visit(ar, c);
}

void write(BinaryWriter& out, const Command& command) {
    out.u8(static_cast<std::uint8_t>(command.index()));
    const CommandWriter writer{.out = &out};
    std::visit([&writer](const auto& c) { transferFields(writer, c); }, command);
}

/// Default-constructs alternative `index` (in range) and reads its fields.
template <std::size_t... I>
Command readAlternative(BinaryReader& in, std::size_t index,
                        std::index_sequence<I...> /*alternatives*/) {
    Command command;
    const CommandReader reader{.in = &in};
    ((index == I ? (command.emplace<I>(), transferFields(reader, std::get<I>(command)), 0) : 0),
     ...);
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
        out.guid(asset.guid);
        out.hash128(asset.hash);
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
        asset.guid = in.guid();
        asset.hash = in.hash128();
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
