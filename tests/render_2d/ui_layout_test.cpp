// SPDX-License-Identifier: Apache-2.0
#include <kagami/render_2d/ui_layout.hpp>

#include <doctest/doctest.h>

#include <array>

using namespace kagami::render_2d;

TEST_CASE("UI row growth redistributes space capped by a child's maximum") {
    const UiStyle container{.padding = 5.0F, .gap = 10.0F, .direction = UiDirection::Row};
    const std::array children{
        UiLayoutChild{.style = {.grow = 1.0F, .maxWidth = 30.0F}, .width = 20.0F},
        UiLayoutChild{.style = {.grow = 1.0F, .minWidth = 20.0F}, .width = 10.0F},
    };
    const auto boxes = layoutUiChildren({0, 0, 100, 50}, container, children);
    REQUIRE(boxes.size() == 2);
    CHECK(boxes[0] == UiRect{5, 5, 30, 40});
    CHECK(boxes[1] == UiRect{45, 5, 50, 40});
}

TEST_CASE("UI column alignment leaves absolute overlays outside flow") {
    const UiStyle container{
        .padding = 5.0F, .gap = 4.0F, .mainAlign = UiAlign::End, .crossAlign = UiAlign::Center};
    const std::array children{
        UiLayoutChild{.width = 10.0F, .height = 10.0F},
        UiLayoutChild{.style = {.absolute = UiRect{2, 3, 4, 5}}},
        UiLayoutChild{.width = 20.0F, .height = 15.0F},
    };
    const auto boxes = layoutUiChildren({10, 20, 60, 80}, container, children);
    REQUIRE(boxes.size() == 3);
    CHECK(boxes[0] == UiRect{35, 66, 10, 10});
    CHECK(boxes[1] == UiRect{12, 23, 4, 5});
    CHECK(boxes[2] == UiRect{30, 80, 20, 15});
}

TEST_CASE("UI snapping preserves a shared edge at each content scale") {
    for (const float scale : {1.0F, 1.5F, 2.0F}) {
        const auto a = snapUiRect({0, 0, 3.5F, 5}, scale);
        const auto b = snapUiRect({3.5F, 0, 3.5F, 5}, scale);
        const auto whole = snapUiRect({0, 0, 7, 5}, scale);
        CHECK(a.x + a.width == b.x);
        CHECK(a.width + b.width == whole.width);
        CHECK(a.height == whole.height);
    }
    CHECK(intersectUiRects({0, 0, 10, 10}, {5, 2, 20, 20}) == UiRect{5, 2, 5, 8});
    CHECK(intersectUiRects({0, 0, 10, 10}, {15, 2, 20, 20}).width == 0.0F);
}

TEST_CASE("UI list computes only visible rows plus one row of overscan") {
    const auto middle = visibleUiRows(10000, 10, 105, 20);
    CHECK(middle.begin == 9);
    CHECK(middle.end == 14);
    const auto top = visibleUiRows(10000, 10, 0, 20);
    CHECK(top.begin == 0);
    CHECK(top.end == 3);
    const auto bottom = visibleUiRows(10000, 10, 99980, 20);
    CHECK(bottom.begin == 9997);
    CHECK(bottom.end == 10000);
    const auto past = visibleUiRows(10000, 10, 100010, 20);
    CHECK(past.begin == 10000);
    CHECK(past.end == 10000);
}
