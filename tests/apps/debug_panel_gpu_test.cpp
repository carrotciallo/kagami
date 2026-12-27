// SPDX-License-Identifier: Apache-2.0
// A picture of the debug panel of Mirror-0 (docs/ui.md §7).
#include "debug_panel_fixture.hpp"
#include "widget_pictures.hpp"

#include <doctest/doctest.h>

namespace kagami::test {

TEST_CASE("widgets: the debug panel looks as its golden") {
    Pictures pictures;
    pictures.check<DebugPanelFixture>("debug_panel", 1, [](DebugPanelFixture& page) {
        page.toggle();
        for (int i = 0; i < 100; ++i) {
            page.frame(i % 30 == 0 ? 0.014F : 0.007F);
        }
    });
}

} // namespace kagami::test
