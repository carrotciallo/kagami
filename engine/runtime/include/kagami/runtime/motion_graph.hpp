// SPDX-License-Identifier: Apache-2.0
#pragma once

// The state machine that an AnimationGraph component plays (docs/gameplay.md §6.2): the content of
// a .kgraph. It names clips, so one graph serves every model that has clips of those names.

#include <kagami/core/error.hpp>
#include <kagami/runtime/components.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {

inline constexpr std::size_t kMaxGraphParameters = 8;
inline constexpr std::size_t kMaxGraphStates = 64;
inline constexpr std::size_t kMaxGraphTransitions = 256;
inline constexpr std::size_t kMaxGraphClips = 8;      ///< Of a state.
inline constexpr std::size_t kMaxGraphConditions = 8; ///< Of a transition.

struct MotionGraph {
    struct Clip {
        std::string name;
        float at = 0.0F; ///< Value of the parameter at which the state shows this clip alone.
    };
    struct State {
        std::string name;
        std::vector<Clip> clips;     ///< Ascending in `at`; more than one are blended.
        std::uint32_t parameter = 0; ///< That blends them.
        float speed = 1.0F;
        bool loop = true;
    };
    enum class Test : std::uint8_t {
        Above, ///< The parameter is above `value`.
        Below,
        Ended, ///< The state has played through once.
    };
    struct Condition {
        Test test = Test::Ended;
        std::uint32_t parameter = 0;
        float value = 0.0F;
    };
    struct Transition {
        std::optional<std::uint32_t> from; ///< None: any state but `to`.
        std::uint32_t to = 0;
        float seconds = 0.0F;
        std::vector<Condition> when; ///< All of them hold.
    };

    std::vector<std::string> parameters;
    std::vector<State> states;           ///< The first one is the start.
    std::vector<Transition> transitions; ///< The first that can go wins.

    [[nodiscard]] std::optional<std::uint32_t> findState(std::string_view name) const;
    [[nodiscard]] std::optional<std::uint32_t> findParameter(std::string_view name) const;
};

/// The limits above, names, indices and ranges.
[[nodiscard]] Result<void> validateMotionGraph(const MotionGraph& graph);
[[nodiscard]] std::vector<std::byte> writeMotionGraph(const MotionGraph& graph);
[[nodiscard]] Result<MotionGraph> readMotionGraph(std::span<const std::byte> bytes);

/// Puts `state` on top of the layers that `component` plays of `graph`; without a fade, it replaces
/// them.
void enterState(AnimationGraph& component, const MotionGraph& graph, std::uint32_t state,
                float fade);

} // namespace kagami::runtime
