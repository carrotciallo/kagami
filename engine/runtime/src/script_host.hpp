// SPDX-License-Identifier: Apache-2.0
#pragma once

// Sandboxed Luau host (Charter §19.4, docs/data_model.md §7). Scripts are stateless per-tick
// handlers: every handler call runs the script chunk afresh in its own sandboxed thread, so
// nothing survives between ticks except what the handler wrote to components. The VM exposes
// no filesystem, network, wall clock, GC introspection or math.random; randomness comes from a
// core PCG32 seeded by (tick, entity). Errors, instruction-budget and memory-budget overruns
// abort only the failing handler, whose effects are discarded, and surface as ScriptError.

#include <kagami/core/error.hpp>
#include <kagami/core/random.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

struct lua_State;

namespace kagami::runtime {

/// 1-63 bytes of [A-Za-z0-9_.-].
[[nodiscard]] bool validScriptName(std::string_view name) noexcept;

[[nodiscard]] std::string_view nameOf(const Script& script) noexcept;
/// The cooked script that `script` names, or none when its name is not a GUID.
[[nodiscard]] std::optional<Guid> scriptAsset(const Script& script) noexcept;

/// Component id of a schema component name, or kNoTypeId.
[[nodiscard]] std::uint32_t componentNamed(std::string_view name) noexcept;
/// Every component fits.
inline constexpr std::size_t kMaxComponentBytes = 224;
/// Scripts and UI bindings may write these components (when the entity has them).
[[nodiscard]] bool writable(std::uint32_t id) noexcept;
/// Validates (and normalizes) a write of component `id`, which `entity` has, held in `bytes`.
[[nodiscard]] Result<void> validateWrite(const Registry& registry, Entity entity, std::uint32_t id,
                                         std::byte* bytes);

class ScriptHost;
[[nodiscard]] ScriptHost& hostOf(lua_State* state);
/// The entity a script argument names; raises a Luau error when it is not an entity id.
[[nodiscard]] Entity entityArgument(lua_State* state, int index);
/// Three finite numbers {x, y, z}; raises a Luau error that calls them `name`.
[[nodiscard]] Vec3d vectorArgument(lua_State* state, int index, const char* name);
/// Calls `read(key, value index)` for every member of the table at `index`; raises a Luau error
/// that says `what` when it is not a table.
void readMembers(lua_State* state, int index, const char* what,
                 const std::function<void(std::string_view, int)>& read);

/// What handlers read and change; no pointer is null.
struct ScriptWorld {
    Registry* registry = nullptr;
    EntityPhysics* physics = nullptr;
    std::vector<ScriptSource>* scripts = nullptr; ///< Sorted by name.
    std::vector<Message>* messages = nullptr;
    std::vector<SoundEvent>* sounds = nullptr;
    std::optional<LoadLevel>* level = nullptr;
    const ActionState* actions = nullptr;
    Navigator* navigator = nullptr;
    std::uint64_t tick = 0;
};

class ScriptHost {
public:
    /// Interrupt safepoints (calls, returns and loop back edges) one handler call may reach.
    static constexpr std::uint64_t kInstructionBudget = 1'000'000;
    /// Bytes the VM may hold across all scripts.
    static constexpr std::size_t kMemoryBudget = std::size_t{64} << 20U;
    /// Full collection runs only when heap use reaches this threshold (or on a memory error).
    static constexpr std::size_t kCollectThreshold = kMemoryBudget / 4;

    ScriptHost();
    ~ScriptHost();
    ScriptHost(const ScriptHost&) = delete;
    ScriptHost& operator=(const ScriptHost&) = delete;
    ScriptHost(ScriptHost&&) = delete;
    ScriptHost& operator=(ScriptHost&&) = delete;

    /// Luau bytecode of `source`, or the compile error.
    [[nodiscard]] static Result<std::string> compile(std::string_view source);

    /// Replaces the loaded scripts (sorted by name). Optional compiled chunks match scripts
    /// in order; otherwise each source must compile.
    void load(std::span<const ScriptSource> scripts, std::span<const std::string> compiled = {});
    /// Installs one script's compiled bytecode, or unloads the script when `bytecode` is empty.
    void set(std::string_view name, std::string_view bytecode);

    /// Loads the cooked scripts that Script components of `registry` name and `scripts` lacks, from
    /// `library`, if there is one.
    [[nodiscard]] Result<void> loadAssets(std::vector<ScriptSource>& scripts,
                                          SimulationLibrary* library, const Registry& registry);

    /// Delivers the due messages and calls `event(self, event)` and `tick(self)` of every entity
    /// with a Script, in entity index order (docs/gameplay.md §3). What a handler does applies when
    /// it returns, so later entities see it.
    void run(const ScriptWorld& world, std::vector<ScriptError>& errors);

    [[nodiscard]] static Result<UiValue> readUiValue(const Registry& registry, Entity entity,
                                                     UiBindingSource source, std::string_view key);
    [[nodiscard]] static Result<void> writeUiValue(Registry& registry, EntityPhysics& physics,
                                                   const SetUiValue& command);
    [[nodiscard]] Result<void> invoke(const ScriptWorld& world, const CallUiScript& command);

private:
    struct Write {
        Entity entity;
        std::uint32_t component = 0;
        std::size_t offset = 0; ///< Into writeBytes_.
        bool teleport = false;  ///< Of a Transform: places the entity, at rest.
    };
    struct Impulse {
        Entity entity;
        Vec3 impulse;
        std::optional<Vec3d> point;
    };
    struct BodyRotation {
        Entity entity;
        Quat delta;
    };
    struct BodyForm {
        Entity entity;
        RigidBody body;
        Model model;
    };
    struct AngularImpulse {
        Entity entity;
        Vec3 impulse;
    };
    struct Spawn {
        SpawnPrefab command;
        const Registry* prefab = nullptr;
        Entity first; ///< The id it will get.
    };
    /// Drops the pending messages of that name to `to`.
    struct Cancel {
        Entity to;
        std::string name;
    };
    /// One compiled script loaded once into the VM registry and cloned per handler thread.
    struct LoadedScript {
        std::string name;
        int chunkRef = 0; ///< Registry reference from lua_ref.
    };

    static void* allocate(void* host, void* block, std::size_t oldSize, std::size_t newSize);
    static void interrupt(lua_State* state, int gc);
    static int luaGet(lua_State* state);
    static int luaSet(lua_State* state);
    static int luaRandom(lua_State* state);
    static int luaTick(lua_State* state);
    static int luaHeld(lua_State* state);
    static int luaPressed(lua_State* state);
    static int luaReleased(lua_State* state);
    static int luaAxis(lua_State* state);
    // script_physics.cpp
    static int luaRaycast(lua_State* state);
    static int luaSweep(lua_State* state);
    static int luaOverlap(lua_State* state);
    static int luaContacts(lua_State* state);
    static int luaCharacter(lua_State* state);
    static int luaImpulse(lua_State* state);
    static int luaAngularImpulse(lua_State* state);
    static int luaBodyVelocity(lua_State* state);
    static int luaTurnBody(lua_State* state);
    static int luaCopyBodyForm(lua_State* state);
    [[nodiscard]] bool bodyPoseTaken(lua_State* state, Entity entity,
                                     bool includeTeleports = true) const;
    [[nodiscard]] bool bodyPlacementClear(lua_State* state, Entity entity, const RigidBody& body,
                                          const physics::Pose& pose) const;
    static int luaFindPath(lua_State* state);
    // script_sound.cpp
    static int luaPlaySound(lua_State* state);
    static int luaMix(lua_State* state);
    static int luaMusic(lua_State* state);
    // script_entities.cpp
    static int luaFindEntity(lua_State* state);
    static int luaSpawn(lua_State* state);
    static int luaRemove(lua_State* state);
    static int luaTeleport(lua_State* state);
    static int luaSend(lua_State* state);
    static int luaCancel(lua_State* state);
    static int luaLoadLevel(lua_State* state);
    static int luaAnimate(lua_State* state); // script_animation.cpp
    // Sandbox wrappers around library functions (the original is upvalue 1).
    static int luaToString(lua_State* state);
    static int luaFormat(lua_State* state);
    static int luaFind(lua_State* state);
    static int luaSplit(lua_State* state);
    static int luaCharged(lua_State* state);

    /// Adds `steps` safepoints to the handler's instruction budget; raises a Luau error past it.
    static void charge(lua_State* state, std::uint64_t steps);
    /// Charges a query over all bodies that costs `weight` times a ray.
    void chargeQuery(lua_State* state, std::uint64_t weight) const;
    /// Sets field `surface` of the table on top to the surface name of a physics material, if any.
    void setSurface(lua_State* state, const Guid& material) const;
    /// Pushes a contact event as `self` sees it.
    void pushContact(lua_State* state, const physics::ContactEvent& event,
                     std::uint64_t self) const;
    void pushHit(lua_State* state, const Result<std::optional<physics::QueryHit>>& hit) const;

    /// Loads `bytecode` once into the VM registry under `name` and returns its lua_ref.
    [[nodiscard]] int loadChunk(std::string_view name, std::string_view bytecode);
    /// Runs a cloned chunk of `script` in a fresh thread and then `body(thread)`.
    [[nodiscard]] std::optional<std::string>
    runAttempt(std::string_view script, int chunkRef, const std::function<bool(lua_State*)>& body);
    /// Runs the chunk of `script` and then `body(thread)`, which returns whether it succeeded and
    /// else leaves the message on the stack; the error message when something failed.
    [[nodiscard]] std::optional<std::string> call(std::string_view script,
                                                  const std::function<bool(lua_State*)>& body);
    /// Calls `event` for the contacts and clip events of `entity` and for `messages`, then `tick`.
    [[nodiscard]] bool callTick(lua_State* thread, Entity entity,
                                std::span<const Message> messages) const;
    void beginHandler(Entity entity);
    void commitHandler();
    /// Whether `entity` is alive, or about to be spawned by this handler, and has a Script.
    [[nodiscard]] bool scripted(Entity entity) const;
    /// The component as this handler sees it (its own pending write, else the registry).
    [[nodiscard]] const std::byte* current(Entity entity, std::uint32_t component) const;
    /// Whether the Light `bytes` written to `entity` is a Sun while another entity, counting
    /// this handler's pending writes, already holds one; charges the scan to the budget.
    [[nodiscard]] bool sunElsewhere(lua_State* state, Entity entity, const std::byte* bytes) const;

    std::size_t memory_ = 0; ///< Before state_: the allocator counts the state's own blocks.
    bool oomHit_ = false;    ///< Set by allocate() when kMemoryBudget rejects an allocation.
    bool collected_ = true;  ///< True when no handler ran since the last full collection.
    std::uint64_t allocatedBytes_ = 0; ///< Monotonic bytes allocated; measures table.clone.
    lua_State* state_ = nullptr;
    std::vector<LoadedScript> scripts_; ///< Sorted by script name.

    // The handler call in progress.
    const ScriptWorld* world_ = nullptr;
    Entity self_;
    std::uint64_t steps_ = 0;
    Pcg32 random_{0, 0};
    std::vector<Write> writes_;
    std::vector<std::byte> writeBytes_;
    std::vector<Impulse> impulses_;
    std::vector<std::variant<BodyRotation, AngularImpulse, BodyForm>> bodyActions_;
    std::vector<SoundStart> sounds_;
    std::optional<AudioMix> mix_;
    std::optional<SetMusic> music_;
    std::vector<Spawn> spawns_;
    std::vector<Entity> removals_;
    std::vector<std::variant<Message, Cancel>> messages_;
    std::size_t sends_ = 0; ///< In messages_.
    std::optional<LoadLevel> level_;
    /// The contacts of the last step by the packed entities they concern, built once per tick.
    std::vector<std::pair<std::uint64_t, const physics::ContactEvent*>> contacts_;
    /// The clip events of this tick, likewise; the names belong to the library.
    std::vector<std::pair<std::uint64_t, std::string_view>> clipEvents_;
};

} // namespace kagami::runtime
