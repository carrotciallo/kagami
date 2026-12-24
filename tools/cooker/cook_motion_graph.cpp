// SPDX-License-Identifier: Apache-2.0
#include "cook_motion_graph.hpp"

#include "json_members.hpp"

#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::MotionGraph;

[[nodiscard]] std::unexpected<Error> invalid(const std::string& path, std::string_view message) {
    return makeError(ErrorCode::InvalidArgument, std::format("{}: {}", path, message));
}

/// Calls `item(value, path)` for every element of the array `key` of `object`; no such member is
/// an empty array.
[[nodiscard]] Result<void> eachOf(const yyjson_val* object, const char* key,
                                  const std::string& where, auto&& item) {
    const yyjson_val* array = yyjson_obj_get(object, key);
    const std::string path = where.empty() ? key : std::format("{}.{}", where, key);
    if (array != nullptr && !yyjson_is_arr(array)) {
        return invalid(path, "expected a list");
    }
    for (std::size_t i = 0; i < yyjson_arr_size(array); ++i) {
        if (Result<void> done = item(yyjson_arr_get(array, i), std::format("{}[{}]", path, i));
            !done) {
            return done;
        }
    }
    return {};
}

[[nodiscard]] Result<std::uint32_t> parameterOf(const MotionGraph& graph, Members& m) {
    const std::string_view name = m.text("parameter");
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (const auto parameter = graph.findParameter(name)) {
        return *parameter;
    }
    return invalid(m.path, std::format("unknown parameter '{}'", name));
}

/// {"parameter": …, "clips": [{"at": 0, "clip": "walk"}, …]}
[[nodiscard]] Result<void> parseBlend(const MotionGraph& graph, const yyjson_val* json,
                                      const std::string& path, MotionGraph::State& state) {
    Members m(json, path, {"parameter", "clips"});
    const auto parameter = parameterOf(graph, m);
    if (!parameter) {
        return std::unexpected(parameter.error());
    }
    state.parameter = *parameter;
    return eachOf(json, "clips", path,
                  [&state](const yyjson_val* item, const std::string& where) -> Result<void> {
                      Members clip(item, where, {"at", "clip"});
                      if (yyjson_obj_get(item, "at") == nullptr) {
                          return invalid(where, R"(needs a value "at" which the clip plays)");
                      }
                      state.clips.push_back(
                          {.name = std::string(clip.text("clip")), .at = clip.number("at", 0.0F)});
                      return clip.result();
                  });
}

[[nodiscard]] Result<void> parseState(MotionGraph& graph, const yyjson_val* json,
                                      const std::string& path) {
    Members m(json, path, {"name", "clip", "blend", "speed", "loop"});
    MotionGraph::State state{.name = std::string(m.text("name")), .speed = m.number("speed", 1.0F)};
    const std::string_view clip = m.text("clip");
    if (auto valid = m.result(); !valid) {
        return valid;
    }
    const yyjson_val* loop = yyjson_obj_get(json, "loop");
    if (loop != nullptr && !yyjson_is_bool(loop)) {
        return invalid(path, "loop is true or false");
    }
    state.loop = loop == nullptr || yyjson_get_bool(loop);
    const yyjson_val* blend = yyjson_obj_get(json, "blend");
    if (clip.empty() == (blend == nullptr)) {
        return invalid(path, R"(needs either a "clip" or a "blend")");
    }
    if (blend == nullptr) {
        state.clips.push_back({.name = std::string(clip)});
    } else if (auto parsed = parseBlend(graph, blend, path + ".blend", state); !parsed) {
        return parsed;
    }
    graph.states.push_back(std::move(state));
    return {};
}

/// {"parameter": …, "above" or "below": value} or {"ended": true}
[[nodiscard]] Result<MotionGraph::Condition>
parseCondition(const MotionGraph& graph, const yyjson_val* json, const std::string& path) {
    Members m(json, path, {"parameter", "above", "below", "ended"});
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    const bool above = yyjson_obj_get(json, "above") != nullptr;
    if (yyjson_is_true(yyjson_obj_get(json, "ended")) && yyjson_obj_size(json) == 1) {
        return MotionGraph::Condition{.test = MotionGraph::Test::Ended};
    }
    if (yyjson_obj_size(json) != 2 || above == (yyjson_obj_get(json, "below") != nullptr)) {
        return invalid(path, R"(needs a "parameter" with "above" or "below", or "ended": true)");
    }
    const float value = m.number(above ? "above" : "below", 0.0F);
    return parameterOf(graph, m).transform([&](std::uint32_t parameter) {
        return MotionGraph::Condition{.test = above ? MotionGraph::Test::Above
                                                    : MotionGraph::Test::Below,
                                      .parameter = parameter,
                                      .value = value};
    });
}

[[nodiscard]] Result<void> parseTransition(MotionGraph& graph, const yyjson_val* json,
                                           const std::string& path) {
    Members m(json, path, {"from", "to", "seconds", "when"});
    const std::string_view from = m.text("from");
    const auto to = graph.findState(m.text("to"));
    MotionGraph::Transition transition{.from = graph.findState(from),
                                       .seconds = m.number("seconds", 0.0F)};
    if (auto valid = m.result(); !valid) {
        return valid;
    }
    if (!to || (!transition.from && from != "*")) {
        return invalid(path, R"("from" (or "*") and "to" need the names of states)");
    }
    transition.to = *to;
    auto conditions =
        eachOf(json, "when", path, [&](const yyjson_val* item, const std::string& where) {
            return parseCondition(graph, item, where).transform([&](const auto& condition) {
                transition.when.push_back(condition);
            });
        });
    if (conditions) {
        graph.transitions.push_back(std::move(transition));
    }
    return conditions;
}

} // namespace

Result<MotionGraph> parseMotionGraph(const yyjson_val* json) {
    MotionGraph graph;
    const Members m(json, "animgraph", {"parameters", "states", "transitions"});
    return m.result()
        .and_then([&] {
            return eachOf(json, "parameters", "",
                          [&](const yyjson_val* item, const std::string& path) -> Result<void> {
                              if (!yyjson_is_str(item)) {
                                  return invalid(path, "expected a name");
                              }
                              graph.parameters.emplace_back(yyjson_get_str(item),
                                                            yyjson_get_len(item));
                              return {};
                          });
        })
        .and_then([&] {
            return eachOf(json, "states", "", [&](const yyjson_val* item, const std::string& path) {
                return parseState(graph, item, path);
            });
        })
        .and_then([&] {
            return eachOf(json, "transitions", "",
                          [&](const yyjson_val* item, const std::string& path) {
                              return parseTransition(graph, item, path);
                          });
        })
        .and_then([&] { return runtime::validateMotionGraph(graph); })
        .transform([&] { return std::move(graph); });
}

} // namespace kagami::cooker
