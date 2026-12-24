// SPDX-License-Identifier: Apache-2.0
// Animation graph sources (docs/gameplay.md §6.2): what they mean, and what fails with its place.
#include "cook_motion_graph.hpp"
#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/json.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <doctest/doctest.h>

#include <filesystem>
#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>

namespace {

using namespace kagami;
using namespace kagami::test;
using runtime::MotionGraph;

constexpr std::string_view kSource = R"({
    "parameters": ["speed", "grounded"],
    "states": [
        {"name": "Move", "blend": {"parameter": "speed", "clips": [
            {"at": 0, "clip": "Idle"}, {"at": 1.5, "clip": "Walk"}]}},
        {"name": "Jump", "clip": "Jump", "speed": 1.25, "loop": false}],
    "transitions": [
        {"from": "Move", "to": "Jump", "seconds": 0.1, "when": [{"parameter": "grounded", "below": 0.5}]},
        {"from": "*", "to": "Move", "seconds": 0.25, "when": [
            {"parameter": "grounded", "above": 0.5}, {"ended": true}]}]})";

/// The message of the error that `source` cooks with, or "".
std::string errorOf(std::string_view source) {
    const auto doc = json::read(source);
    REQUIRE(doc.has_value());
    const auto graph = cooker::parseMotionGraph(yyjson_doc_get_root(doc->get()));
    return graph ? std::string{} : graph.error().message;
}

} // namespace

TEST_CASE("an animation graph cooks into the graph that its file describes") {
    const ScratchDir root("cooker-graph");
    const std::filesystem::path source = root.path() / "source";
    std::filesystem::create_directories(source);
    const Guid guid = deriveGuid(Guid{}, "graph");
    writeText(source / "hero.animgraph.json", kSource);
    writeText(source / "hero.animgraph.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(guid)));
    REQUIRE(cook(source, root.path() / "out").failed == 0);

    auto library = runtime::SimulationLibrary::open(root.path() / "out");
    REQUIRE(library.has_value());
    const auto loaded = library->motionGraph(guid);
    REQUIRE(loaded.has_value());
    const MotionGraph& graph = **loaded;
    REQUIRE(graph.states.size() == 2);
    const MotionGraph::State& move = graph.states[0];
    REQUIRE(move.clips.size() == 2);
    CHECK(move.clips[1].name == "Walk");
    CHECK(move.clips[1].at == 1.5F);
    CHECK(move.parameter == 0);
    CHECK(move.speed == 1.0F);
    CHECK(move.loop);
    CHECK(graph.states[1].speed == 1.25F);
    CHECK_FALSE(graph.states[1].loop);
    REQUIRE(graph.transitions.size() == 2);
    const MotionGraph::Transition& jump = graph.transitions[0];
    CHECK(jump.from == 0U);
    CHECK(jump.to == 1);
    CHECK(jump.seconds == 0.1F);
    REQUIRE(jump.when.size() == 1);
    CHECK(jump.when[0].test == MotionGraph::Test::Below);
    CHECK(jump.when[0].parameter == 1);
    CHECK(jump.when[0].value == 0.5F);
    CHECK_FALSE(graph.transitions[1].from.has_value());
    REQUIRE(graph.transitions[1].when.size() == 2);
    CHECK(graph.transitions[1].when[1].test == MotionGraph::Test::Ended);
}

TEST_CASE("a mistake in an animation graph fails with its place") {
    CHECK(errorOf(kSource).empty());
    const auto fails = [](std::string_view old, std::string_view with, std::string_view reason) {
        std::string source(kSource);
        const std::size_t at = source.find(old);
        REQUIRE(at != std::string::npos);
        source.replace(at, old.size(), with);
        const std::string error = errorOf(source);
        CAPTURE(source);
        CAPTURE(error);
        CHECK(error.contains(reason));
    };
    fails(R"("parameters")", R"("params")", "params");
    fails(R"("parameter": "speed")", R"("parameter": "sped")", "states[0].blend");
    fails(R"("clip": "Jump",)", "", "states[1]");
    fails(R"("clip": "Idle")", R"("clp": "Idle")", "clips[0]");
    fails(R"("loop": false)", R"("loop": 0)", "states[1]");
    fails(R"("at": 1.5)", R"("at": 0)", "ascending");
    fails(R"("to": "Jump")", R"("to": "Fly")", "transitions[0]");
    fails(R"("below": 0.5)", R"("below": 0.5, "above": 0.1)", "transitions[0].when[0]");
    fails(R"("ended": true)", R"("ended": false)", "transitions[1].when[1]");
    fails(R"([{"parameter": "grounded", "below": 0.5}])", "[]", "transition 0");
    fails(R"("grounded"],)", R"("grounded", "speed"],)", "different names");
}
