// SPDX-License-Identifier: Apache-2.0
#pragma once

// Sandboxed Luau host (Charter §19.4, docs/data_model.md §7). Scripts are stateless per-tick
// handlers: every handler call runs the script chunk afresh in its own sandboxed thread, so
// nothing survives between ticks except what the handler wrote to components. The VM exposes
// no filesystem, network, wall clock, GC introspection or math.random; randomness comes from a
// core PCG32 seeded by (tick, entity). Errors, instruction-budget and memory-budget overruns
// abort only the failing handler, whose writes are discarded, and surface as ScriptError.

#include <kagami/core/error.hpp>
#include <kagami/core/random.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct lua_State;

namespace kagami::runtime {

/// 1-63 bytes of [A-Za-z0-9_.-].
[[nodiscard]] bool validScriptName(std::string_view name) noexcept;

/// Component id of a schema component name, or kNoTypeId.
[[nodiscard]] std::uint32_t componentNamed(std::string_view name) noexcept;
/// Every component fits.
inline constexpr std::size_t kMaxComponentBytes = 160;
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

class ScriptHost {
public:
    /// Interrupt safepoints (calls, returns and loop back edges) one handler call may reach.
    static constexpr std::uint64_t kInstructionBudget = 1'000'000;
    /// Bytes the VM may hold across all scripts.
    static constexpr std::size_t kMemoryBudget = std::size_t{64} << 20U;

    ScriptHost();
    ~ScriptHost();
    ScriptHost(const ScriptHost&) = delete;
    ScriptHost& operator=(const ScriptHost&) = delete;
    ScriptHost(ScriptHost&&) = delete;
    ScriptHost& operator=(ScriptHost&&) = delete;

    /// Luau bytecode of `source`, or the compile error.
    [[nodiscard]] static Result<std::string> compile(std::string_view source);

    /// Replaces the loaded scripts (sorted by name); each source must compile.
    void load(std::span<const ScriptSource> scripts);
    /// Installs one script's compiled bytecode, or unloads the script when `bytecode` is empty.
    void set(std::string_view name, std::string bytecode);

    /// Calls `tick(self)` of every entity with a Script, in entity index order. A handler's
    /// component writes apply when it returns, so later entities see them.
    void run(Registry& registry, EntityPhysics& physics, std::uint64_t tick,
             std::vector<ScriptError>& errors, std::vector<SoundEvent>& sounds);

    [[nodiscard]] static Result<UiValue> readUiValue(const Registry& registry, Entity entity,
                                                     UiBindingSource source, std::string_view key);
    [[nodiscard]] static Result<void> writeUiValue(Registry& registry, EntityPhysics& physics,
                                                   const SetUiValue& command);
    [[nodiscard]] Result<void> invoke(Registry& registry, EntityPhysics& physics,
                                      std::uint64_t tick, const CallUiScript& command,
                                      std::vector<SoundEvent>& sounds);

private:
    struct Write {
        Entity entity;
        std::uint32_t component = 0;
        std::size_t offset = 0; ///< Into writeBytes_.
    };
    struct Impulse {
        Entity entity;
        Vec3 impulse;
        std::optional<Vec3d> point;
    };

    static void* allocate(void* host, void* block, std::size_t oldSize, std::size_t newSize);
    static void interrupt(lua_State* state, int gc);
    static int luaGet(lua_State* state);
    static int luaSet(lua_State* state);
    static int luaRandom(lua_State* state);
    static int luaTick(lua_State* state);
    // script_physics.cpp
    static int luaRaycast(lua_State* state);
    static int luaSweep(lua_State* state);
    static int luaOverlap(lua_State* state);
    static int luaContacts(lua_State* state);
    static int luaCharacter(lua_State* state);
    static int luaImpulse(lua_State* state);
    static int luaPlaySound(lua_State* state); // script_sound.cpp
    // Sandbox wrappers around library functions (the original is upvalue 1).
    static int luaToString(lua_State* state);
    static int luaFormat(lua_State* state);
    static int luaFind(lua_State* state);
    static int luaSplit(lua_State* state);

    /// Adds `steps` safepoints to the handler's instruction budget; raises a Luau error past it.
    static void charge(lua_State* state, std::uint64_t steps);
    /// Charges a query over all bodies that costs `weight` times a ray.
    void chargeQuery(lua_State* state, std::uint64_t weight) const;
    /// Sets field `surface` of the table on top to the surface name of a physics material, if any.
    void setSurface(lua_State* state, const Guid& material) const;
    void pushHit(lua_State* state, const Result<std::optional<physics::QueryHit>>& hit) const;

    /// Runs one handler; the error message when it failed.
    [[nodiscard]] std::optional<std::string> call(Entity entity, std::string_view script,
                                                  const char* handler);
    void beginHandler(Entity entity);
    void commitHandler(Registry& registry, EntityPhysics& physics,
                       std::vector<SoundEvent>& sounds) const;
    /// The component as this handler sees it (its own pending write, else the registry).
    [[nodiscard]] const std::byte* current(Entity entity, std::uint32_t component) const;
    /// Whether the Light `bytes` written to `entity` is a Sun while another entity, counting
    /// this handler's pending writes, already holds one; charges the scan to the budget.
    [[nodiscard]] bool sunElsewhere(lua_State* state, Entity entity, const std::byte* bytes) const;

    std::size_t memory_ = 0; ///< Before state_: the allocator counts the state's own blocks.
    lua_State* state_ = nullptr;
    std::vector<std::pair<std::string, std::string>> bytecode_; ///< Sorted by script name.

    // The handler call in progress.
    Registry* registry_ = nullptr;
    const EntityPhysics* physics_ = nullptr;
    std::uint64_t tick_ = 0;
    std::uint64_t steps_ = 0;
    Pcg32 random_{0, 0};
    std::vector<Write> writes_;
    std::vector<std::byte> writeBytes_;
    std::vector<Impulse> impulses_;
    std::vector<SoundStart> sounds_;
};

} // namespace kagami::runtime
