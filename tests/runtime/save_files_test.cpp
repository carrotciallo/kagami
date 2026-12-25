// SPDX-License-Identifier: Apache-2.0
// Saved games on disk, with the gate G-save (docs/shipping.md §4, §9).
#include "scratch_dir.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/save_files.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr std::string_view kGame = "dev.kagami.test";

SaveFile sample(std::uint64_t seconds = 312) {
    return {
        .about = {.level = "The \"Garden\"", .seconds = seconds, .savedAt = "2026-12-24T14:00:00Z"},
        .state = {
            .level = {.high = 5, .low = 1},
            .entities = {{.key = 3,
                          .transform = Transform{.position = {0.1, -1e-17, 12345.678901234567},
                                                 .rotation = {0.0F, 0.6F, 0.0F, 0.8F}},
                          .state = ScriptState{.values = {0.1, 1.0 / 3.0, -0.0, 1e300}}},
                         {.key = 7, .transform = {}, .state = {}},
                         {.key = 4000000000U,
                          .transform = {},
                          .state = ScriptState{.values = {5.0}}}},
            .removed = {1, 9}}};
}

/// Equal means equal text, which holds every bit of the numbers.
bool same(const SaveFile& a, const SaveFile& b) {
    return saveJson(kGame, a) == saveJson(kGame, b);
}

std::string replaced(std::string text, std::string_view from, std::string_view to) {
    const std::size_t at = text.find(from);
    REQUIRE(at != std::string::npos);
    return text.replace(at, from.size(), to);
}

void overwrite(const std::filesystem::path& path, std::string_view text) {
    REQUIRE(platform::writeFileAtomic(path, std::as_bytes(std::span(text))).has_value());
}

} // namespace

TEST_CASE("a saved game survives the round trip bit by bit") {
    const SaveFile save = sample();
    const auto read = parseSave(kGame, saveJson(kGame, save));
    INFO((read ? std::string{} : read.error().message));
    REQUIRE(read.has_value());
    CHECK((read->about == save.about));
    CHECK(read->state.level == save.state.level);
    CHECK(read->state.removed == save.state.removed);
    REQUIRE(read->state.entities.size() == 3);
    const SavedEntity& hero = read->state.entities.front();
    CHECK(hero.transform.value_or(Transform{}).position ==
          save.state.entities[0].transform.value_or(Transform{}).position);
    CHECK(hero.state.value_or(ScriptState{}).values ==
          save.state.entities[0].state.value_or(ScriptState{}).values);
    CHECK_FALSE(read->state.entities[1].transform.has_value());
    CHECK_FALSE(read->state.entities[1].state.has_value());
    CHECK(read->state.entities[2].key == 4000000000U);
}

TEST_CASE("an older schema migrates; newer files and those of other games are not damaged") {
    const std::string text = saveJson(kGame, sample());
    const std::string schema = std::format("\"schema_version\": {}", kSchemaVersion);
    const auto older = parseSave(kGame, replaced(text, schema, "\"schema_version\": 20"));
    INFO((older ? std::string{} : older.error().message));
    REQUIRE(older.has_value());
    CHECK(same(*older, sample()));

    const auto codeOf = [](const Result<SaveFile>& result) {
        REQUIRE_FALSE(result.has_value());
        return result.error().code;
    };
    const auto newer = std::format("\"schema_version\": {}", kSchemaVersion + 1);
    CHECK((codeOf(parseSave(kGame, replaced(text, schema, newer))) == ErrorCode::Unsupported));
    CHECK((codeOf(parseSave(kGame, replaced(text, R"("save_version": 1)",
                                            R"("save_version": 2)"))) == ErrorCode::Unsupported));
    CHECK((codeOf(parseSave("dev.kagami.other", text)) == ErrorCode::Unsupported));

    struct Damage {
        std::string_view from, to;
    };
    for (const Damage& damage :
         {Damage{R"("save_version": 1)", R"("save_version": -1)"},
          Damage{R"("level": "0000)", R"("level": "x000)"}, Damage{R"("removed")", R"("Removed")"},
          Damage{R"("scene")", R"("Scene")"}, Damage{R"("key": 3)", R"("key": -3)"},
          Damage{R"("position")", R"("Position")"}, Damage{"1e300", "1e999"}}) {
        CAPTURE(damage.to);
        CHECK((codeOf(parseSave(kGame, replaced(text, damage.from, damage.to))) ==
               ErrorCode::InvalidArgument));
    }
    // Cut off anywhere it is damaged, and never more than that.
    for (std::size_t size = 0; size + 2 < text.size(); size += 37) {
        CAPTURE(size);
        CHECK((codeOf(parseSave(kGame, std::string_view(text).substr(0, size))) ==
               ErrorCode::InvalidArgument));
    }
}

TEST_CASE("G-save: a slot has a good file after damage at any step") {
    const test::ScratchDir scratch("save-test");
    const auto directory = scratch.path() / "saves"; // As at the first start: not there yet.
    const SaveSlots slots(directory, std::string(kGame));
    const auto last = directory / "auto.json";
    const auto before = directory / "auto.previous.json";
    CHECK(slots.list().empty());
    CHECK_FALSE(slots.read("auto").has_value());

    REQUIRE(slots.write("auto", sample(1)).has_value());
    CHECK_FALSE(std::filesystem::exists(before));
    REQUIRE(slots.write("auto", sample(2)).has_value());
    const auto expect = [&](std::uint64_t seconds, bool previous) {
        const auto slot = slots.read("auto");
        REQUIRE(slot.has_value());
        REQUIRE(slot->save.has_value());
        CHECK(slot->save->about.seconds == seconds);
        CHECK(slot->previous == previous);
        CHECK(slot->problem.empty() == !previous);
    };
    expect(2, false);

    // A power cut between the two files, and one while the disk had only part of the last.
    std::filesystem::remove(last);
    expect(1, true);
    overwrite(last, R"({"save_version": 1, "ga)");
    expect(1, true);
    // A damaged file does not push the good one out.
    REQUIRE(slots.write("auto", sample(3)).has_value());
    expect(3, false);
    overwrite(last, "");
    expect(1, true);

    // Nothing hides a file of a newer version, and saving over it keeps it.
    const std::string newer =
        replaced(saveJson(kGame, sample(9)), R"("save_version": 1)", R"("save_version": 2)");
    overwrite(last, newer);
    const auto refused = slots.read("auto");
    REQUIRE(refused.has_value());
    CHECK_FALSE(refused->save.has_value());
    CHECK(refused->problem.contains("newer"));
    REQUIRE(slots.write("auto", sample(4)).has_value());
    CHECK(std::filesystem::file_size(before) == newer.size());

    // Both damaged: the menu shows the slot, and why it is of no use.
    overwrite(last, "{");
    overwrite(before, "{");
    REQUIRE(slots.write("slot_1", sample(5)).has_value());
    overwrite(directory / "notes.txt", "no saved game");
    overwrite(directory / "Not a slot.json", "{}");
    const auto list = slots.list();
    REQUIRE(list.size() == 2);
    CHECK(list[0].name == "auto");
    CHECK_FALSE(list[0].save.has_value());
    CHECK_FALSE(list[0].problem.empty());
    CHECK(list[1].name == "slot_1");
    CHECK(same(list[1].save.value_or(SaveFile{}), sample(5)));

    for (const char* wrong : {"", "..", "a/b", "A", "con", "com1", "lpt9", "a.b",
                              "a_slot_with_a_name_that_is_too_long"}) {
        CAPTURE(wrong);
        CHECK_FALSE(slots.write(wrong, sample()).has_value());
        CHECK_FALSE(slots.read(wrong).has_value());
    }
}

} // namespace kagami::runtime
