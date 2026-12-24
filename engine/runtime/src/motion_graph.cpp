// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/motion_graph.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <functional>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kMagic = 0x4850474B; // "KGPH"
constexpr std::uint32_t kVersion = 1;
constexpr std::size_t kMaxName = 63;
constexpr float kMaxSpeed = 100.0F;
constexpr float kMaxFade = 60.0F;

[[nodiscard]] std::unexpected<Error> invalid(std::string message) {
    return makeError(ErrorCode::InvalidArgument, std::move(message));
}

[[nodiscard]] bool validName(std::string_view name) {
    return !name.empty() && name.size() <= kMaxName && !name.contains('\0');
}

/// Whether the names are valid and all different.
template <typename T>
[[nodiscard]] bool validNames(const std::vector<T>& items, auto projection) {
    for (auto it = items.begin(); it != items.end(); ++it) {
        const std::string& name = std::invoke(projection, *it);
        if (!validName(name) || std::ranges::contains(items.begin(), it, name, projection)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] Result<void> validateState(const MotionGraph& graph,
                                         const MotionGraph::State& state) {
    if (state.clips.empty() || state.clips.size() > kMaxGraphClips ||
        !std::ranges::all_of(state.clips, validName, &MotionGraph::Clip::name)) {
        return invalid(
            std::format("state '{}' needs 1 to {} clips with names", state.name, kMaxGraphClips));
    }
    if (state.clips.size() > 1 && state.parameter >= graph.parameters.size()) {
        return invalid(std::format("state '{}' blends along an unknown parameter", state.name));
    }
    // False for NaN.
    const auto ascending = [](float a, float b) { return a < b; };
    if (!std::isfinite(state.clips.front().at) || !std::isfinite(state.clips.back().at) ||
        std::ranges::adjacent_find(state.clips, std::not_fn(ascending), &MotionGraph::Clip::at) !=
            state.clips.end()) {
        return invalid(
            std::format("the clips of state '{}' need finite, ascending places", state.name));
    }
    const bool playable = state.speed >= 0.0F && state.speed <= kMaxSpeed; // False for NaN.
    if (!playable) {
        return invalid(std::format("the speed of state '{}' must be in [0, 100]", state.name));
    }
    return {};
}

[[nodiscard]] bool validTransition(const MotionGraph& graph,
                                   const MotionGraph::Transition& transition) {
    return transition.to < graph.states.size() &&
           transition.from.value_or(0) < graph.states.size() && transition.seconds >= 0.0F &&
           transition.seconds <= kMaxFade && !transition.when.empty() &&
           transition.when.size() <= kMaxGraphConditions &&
           std::ranges::all_of(
               transition.when,
               [&](const MotionGraph::Condition& condition) {
                   return condition.test == MotionGraph::Test::Ended ||
                          (condition.parameter < graph.parameters.size() &&
                           std::isfinite(condition.value));
               });
}

} // namespace

std::optional<std::uint32_t> MotionGraph::findState(std::string_view name) const {
    const auto it = std::ranges::find(states, name, &State::name);
    return it != states.end() ? std::optional(static_cast<std::uint32_t>(it - states.begin()))
                              : std::nullopt;
}

std::optional<std::uint32_t> MotionGraph::findParameter(std::string_view name) const {
    const auto it = std::ranges::find(parameters, name);
    return it != parameters.end()
               ? std::optional(static_cast<std::uint32_t>(it - parameters.begin()))
               : std::nullopt;
}

Result<void> validateMotionGraph(const MotionGraph& graph) {
    if (graph.parameters.size() > kMaxGraphParameters ||
        !validNames(graph.parameters, std::identity{}) ||
        graph.findParameter("state")) { // kagami.animate() uses the word.
        return invalid(std::format("a graph has at most {} parameters with different names of 1 to "
                                   "{} bytes, none of them 'state'",
                                   kMaxGraphParameters, kMaxName));
    }
    if (graph.states.empty() || graph.states.size() > kMaxGraphStates ||
        !validNames(graph.states, &MotionGraph::State::name)) {
        return invalid(std::format("a graph has 1 to {} states with different names of 1 to {} "
                                   "bytes",
                                   kMaxGraphStates, kMaxName));
    }
    for (const MotionGraph::State& state : graph.states) {
        if (auto valid = validateState(graph, state); !valid) {
            return valid;
        }
    }
    if (graph.transitions.size() > kMaxGraphTransitions) {
        return invalid(std::format("a graph has at most {} transitions", kMaxGraphTransitions));
    }
    for (std::size_t i = 0; i < graph.transitions.size(); ++i) {
        if (!validTransition(graph, graph.transitions[i])) {
            return invalid(std::format("transition {} needs known states and parameters, 0 to {} "
                                       "seconds and 1 to {} conditions",
                                       i, kMaxFade, kMaxGraphConditions));
        }
    }
    return {};
}

std::vector<std::byte> writeMotionGraph(const MotionGraph& graph) {
    BinaryWriter out;
    out.u32(kMagic);
    out.u32(kVersion);
    const auto count = [&out](const auto& items) {
        out.u32(static_cast<std::uint32_t>(items.size()));
    };
    count(graph.parameters);
    for (const std::string& name : graph.parameters) {
        out.string(name);
    }
    count(graph.states);
    for (const MotionGraph::State& state : graph.states) {
        out.string(state.name);
        count(state.clips);
        for (const MotionGraph::Clip& clip : state.clips) {
            out.string(clip.name);
            out.f32(clip.at);
        }
        out.u32(state.parameter);
        out.f32(state.speed);
        out.u32(state.loop ? 1 : 0);
    }
    count(graph.transitions);
    for (const MotionGraph::Transition& transition : graph.transitions) {
        out.u32(transition.from ? *transition.from + 1 : 0);
        out.u32(transition.to);
        out.f32(transition.seconds);
        count(transition.when);
        for (const MotionGraph::Condition& condition : transition.when) {
            out.u32(static_cast<std::uint32_t>(condition.test));
            out.u32(condition.parameter);
            out.f32(condition.value);
        }
    }
    return out.take();
}

Result<MotionGraph> readMotionGraph(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    const std::uint32_t magic = in.u32();
    if (magic != kMagic || in.u32() != kVersion) {
        return invalid("not a .kgraph of this version (re-cook the source)");
    }
    MotionGraph graph;
    const auto each = [&in](auto& items, auto&& read) {
        const std::uint32_t count = in.u32();
        for (std::uint32_t i = 0; in.ok() && i < count; ++i) {
            read(items.emplace_back());
        }
    };
    each(graph.parameters, [&in](std::string& name) { name = in.string(); });
    each(graph.states, [&](MotionGraph::State& state) {
        state.name = in.string();
        each(state.clips, [&in](MotionGraph::Clip& clip) {
            clip.name = in.string();
            clip.at = in.f32();
        });
        state.parameter = in.u32();
        state.speed = in.f32();
        state.loop = in.u32() != 0;
    });
    each(graph.transitions, [&](MotionGraph::Transition& transition) {
        const std::uint32_t from = in.u32();
        transition.from = from != 0 ? std::optional(from - 1) : std::nullopt;
        transition.to = in.u32();
        transition.seconds = in.f32();
        each(transition.when, [&in](MotionGraph::Condition& condition) {
            const std::uint32_t test = in.u32();
            if (test > static_cast<std::uint32_t>(MotionGraph::Test::Ended)) {
                in.fail();
                return;
            }
            condition.test = static_cast<MotionGraph::Test>(test);
            condition.parameter = in.u32();
            condition.value = in.f32();
        });
    });
    if (!in.ok() || in.remaining() != 0) {
        return invalid("corrupt .kgraph");
    }
    return validateMotionGraph(graph).transform([&] { return std::move(graph); });
}

} // namespace kagami::runtime
