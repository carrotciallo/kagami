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
    void run(Registry& registry, std::uint64_t tick, std::vector<ScriptError>& errors);

    [[nodiscard]] static Result<UiValue> readUiValue(const Registry& registry, Entity entity,
                                                     UiBindingSource source, std::string_view key);
    [[nodiscard]] static Result<void> writeUiValue(Registry& registry, const SetUiValue& command);
    [[nodiscard]] Result<void> invoke(Registry& registry, std::uint64_t tick,
                                      const CallUiScript& command);

private:
    struct Write {
        Entity entity;
        std::uint32_t component = 0;
        std::size_t offset = 0; ///< Into writeBytes_.
    };

    static void* allocate(void* host, void* block, std::size_t oldSize, std::size_t newSize);
    static void interrupt(lua_State* state, int gc);
    static int luaGet(lua_State* state);
    static int luaSet(lua_State* state);
    static int luaRandom(lua_State* state);
    static int luaTick(lua_State* state);
    // Sandbox wrappers around library functions (the original is upvalue 1).
    static int luaToString(lua_State* state);
    static int luaFormat(lua_State* state);
    static int luaFind(lua_State* state);
    static int luaSplit(lua_State* state);

    /// Adds `steps` safepoints to the handler's instruction budget; raises a Luau error past it.
    static void charge(lua_State* state, std::uint64_t steps);

    /// Runs one handler; the error message when it failed.
    [[nodiscard]] std::optional<std::string> call(Entity entity, std::string_view script,
                                                  const char* handler);
    void beginHandler(Entity entity);
    void commitHandler(Registry& registry) const;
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
    std::uint64_t tick_ = 0;
    std::uint64_t steps_ = 0;
    Pcg32 random_{0, 0};
    std::vector<Write> writes_;
    std::vector<std::byte> writeBytes_;
};

} // namespace kagami::runtime
