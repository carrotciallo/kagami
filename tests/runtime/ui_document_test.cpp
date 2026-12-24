// SPDX-License-Identifier: Apache-2.0
#include <kagami/runtime/ui_document.hpp>

#include <doctest/doctest.h>

#include <array>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

TEST_CASE("UI document reads styles, locale strings, bindings and named dispatch targets") {
    auto parsed = parseUiDocument(R"json({
        "defaultLocale":"en",
        "locales":{"en":{"ready":"Ready"},"zh":{"ready":"就绪"}},
        "root":{"kind":"box","id":"menu","style":{"direction":"row","padding":4,"gap":2},
            "children":[
                {"kind":"button","id":"start","textKey":"ready","neighbors":{"right":"speed"}},
                {"kind":"slider","id":"speed","value":0.25,"width":80},
                {"kind":"text","id":"label","style":{"absolute":{"x":-2,"y":0,"width":20,"height":12}}}
            ]},
        "bindings":[
            {"node":"speed","property":"value","source":"ecs","entity":"player","key":"Light.intensity"},
            {"node":"label","property":"text","source":"luau","entity":"player","key":"2"}
        ],
        "dispatch":[
            {"node":"start","event":"activate","action":"start_game"},
            {"node":"speed","event":"valueChanged","script":"player.refresh"}
        ]
    })json");
    REQUIRE(parsed.has_value());
    CHECK(parsed->defaultLocale == "en");
    CHECK(parsed->locales.at("zh").at("ready") == "就绪");
    CHECK(parsed->root.desc.style.direction == render_2d::UiDirection::Row);
    CHECK(parsed->root.desc.style.padding == 4.0F);
    REQUIRE(parsed->root.children.size() == 3);
    CHECK(parsed->root.children[0].neighbors[1] == "speed");
    CHECK(parsed->root.children[0].textKey == "ready");
    CHECK(parsed->root.children[1].desc.value == 0.25F);
    const auto absolute = parsed->root.children[2].desc.style.absolute;
    CHECK(absolute == render_2d::UiRect{-2.0F, 0.0F, 20.0F, 12.0F});
    REQUIRE(parsed->bindings.size() == 2);
    CHECK(parsed->bindings[0].source == UiBindingSource::Ecs);
    CHECK(parsed->bindings[1].property == UiBindingProperty::Text);
    REQUIRE(parsed->dispatch.size() == 2);
    CHECK(parsed->dispatch[0].target == "start_game");
    CHECK(parsed->dispatch[1].kind == UiDispatchKind::Script);
}

TEST_CASE("UI document reads the look of a node") {
    const auto parsed = parseUiDocument(R"json({"root":{"kind":"image","id":"logo",
        "image":"00000000-0000-0009-0000-00000000000A","slice":[4,5,6,7],"font":"title",
        "textColor":"#0a0B0c","textSize":24,
        "paint":{"fill":"#11223344","accent":"#FFFFFF","radius":3,"borderWidth":0}}})json");
    REQUIRE(parsed.has_value());
    const auto& desc = parsed->root.desc;
    CHECK(desc.image == "00000000-0000-0009-0000-00000000000a");
    CHECK(desc.slice.left == 4.0F);
    CHECK(desc.slice.top == 5.0F);
    CHECK(desc.slice.right == 6.0F);
    CHECK(desc.slice.bottom == 7.0F);
    CHECK(parsed->root.font == "title");
    CHECK(desc.textStyle.color == 0x0A0B0CFFU);
    CHECK(desc.textStyle.pixelSize == 24.0F);
    CHECK(desc.paint.fill == 0x11223344U);
    CHECK(desc.paint.accent == 0xFFFFFFFFU);
    CHECK_FALSE(desc.paint.border.has_value());
    CHECK(desc.paint.radius == 3.0F);
    CHECK(desc.paint.borderWidth == 0.0F);
}

TEST_CASE("UI document cuts text with an ellipsis after one line or more") {
    const auto parsed = parseUiDocument(R"json({"root":{"kind":"box","id":"root","children":[
        {"kind":"text","id":"wrapped","overflow":"wrap"},
        {"kind":"text","id":"one","overflow":"ellipsis"},
        {"kind":"button","id":"two","overflow":"ellipsis","maxLines":2}]}})json");
    REQUIRE(parsed.has_value());
    CHECK(parsed->root.children[0].desc.maxLines == 0);
    CHECK(parsed->root.children[1].desc.maxLines == 1);
    CHECK(parsed->root.children[2].desc.maxLines == 2);
}

TEST_CASE("UI document rejects malformed fields and unresolved references at their JSON paths") {
    const std::array<std::pair<std::string_view, std::string_view>, 29> bad{{
        {R"({"root":{"kind":"image","id":"root","image":"logo.png"}})", "$.root.image:"},
        {R"({"root":{"kind":"image","id":"root","slice":[1,2]}})", "$.root.slice:"},
        {R"({"root":{"kind":"image","id":"root","slice":[1,2,-3,4]}})", "$.root.slice[2]:"},
        {R"({"root":{"kind":"text","id":"root","maxLines":2}})", "$.root.maxLines:"},
        {R"({"root":{"kind":"text","id":"root","overflow":"ellipsis","maxLines":0}})",
         "$.root.maxLines:"},
        {R"({"root":{"kind":"text_field","id":"root","overflow":"ellipsis"}})", "$.root.overflow:"},
        {R"({"root":{"kind":"box","id":"root","paint":{"fill":"red"}}})", "$.root.paint.fill:"},
        {R"({"root":{"kind":"box","id":"root","paint":{"border":"#12345G"}}})",
         "$.root.paint.border:"},
        {R"({"root":{"kind":"box","id":"root","textColor":"#1234567"}})", "$.root.textColor:"},
        {R"({"root":{"kind":"box","id":"root","textSize":0}})", "$.root.textSize:"},
        {"{", "$:"},
        {R"({"root":{"kind":"box","id":"root","width":"wide"}})", "$.root.width:"},
        {R"({"root":{"kind":"box","id":"root","id":"again"}})", "$.root.id:"},
        {R"({"root":{"kind":"box","id":"root","children":[{"kind":"text","id":"root"}]}})",
         "$.root.children[0].id:"},
        {R"({"root":{"kind":"box","id":"root","style":{"gapp":4}}})", "$.root.style.gapp:"},
        {R"({"root":{"kind":"box","id":"root","style":{"minWidth":4,"maxWidth":2}}})",
         "$.root.style.maxWidth:"},
        {R"({"root":{"kind":"button","id":"root","neighbors":{"right":"missing"}}})",
         "$.root.neighbors.right:"},
        {R"({"root":{"kind":"box","id":"root"},"defaultLocale":"missing","locales":{"en":{}}})",
         "$.defaultLocale:"},
        {R"({"root":{"kind":"box","id":"root"},"locales":{"en":{"ready":"a","ready":"b"}}})",
         "$.locales[en][ready]:"},
        {R"({"root":{"kind":"box","id":"root"},"locales":{"en":{"ready":6}}})",
         "$.locales[en][ready]:"},
        {R"({"root":{"kind":"box","id":"root"},"dispatch":[{"node":"other","event":"activate","action":"go"}]})",
         "$.dispatch[0].node:"},
        {R"({"root":{"kind":"button","id":"root"},"dispatch":[{"node":"root","event":"activate","action":""}]})",
         "$.dispatch[0].action:"},
        {R"({"root":{"kind":"button","id":"root"},"dispatch":[{"node":"root","event":"activate","script":"x."}]})",
         "$.dispatch[0].script:"},
        {R"({"root":{"kind":"toggle","id":"root"},"bindings":[{"node":"root","property":"value","source":"luau","entity":"player","key":"9"}]})",
         "$.bindings[0].key:"},
        {R"({"root":{"kind":"text","id":"root","textKey":"title"},"bindings":[{"node":"root","property":"text","source":"ecs","entity":"player","key":"Light.intensity"}]})",
         "$.bindings[0].property:"},
        {R"({"root":{"kind":"box","id":"root"},"bindings":[{"node":"root","property":"shown","source":"luau","entity":"player","key":"1"}]})",
         "$.bindings[0].property:"},
        {R"({"root":{"kind":"text","id":"root"},"bindings":[{"node":"root","property":"text","source":"app","entity":"player","key":"title"}]})",
         "$.bindings[0].entity:"},
        {R"({"root":{"kind":"text","id":"root"},"bindings":[{"node":"root","property":"text","source":"app"}]})",
         "$.bindings[0].key:"},
        {R"({"root":{"kind":"button","id":"root"},"dispatch":[{"node":"root","event":"activate","action":"go","app":"go"}]})",
         "$.dispatch[0]:"},
    }};
    for (const auto& [json, path] : bad) {
        const auto result = parseUiDocument(json);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().message.starts_with(path));
    }
}

TEST_CASE("Missing translations remain valid for runtime key fallback") {
    const auto doc = parseUiDocument(R"json({
        "root":{"kind":"text","id":"root","textKey":"missing"},
        "defaultLocale":"en","locales":{"en":{},"zh":{}}
    })json");
    REQUIRE(doc.has_value());
    CHECK(doc->root.textKey == "missing");
}

} // namespace
} // namespace kagami::runtime
