-- SPDX-License-Identifier: Apache-2.0
-- Leads to the study, and takes the hero along.
local STUDY = "a007fe0f-d909-589e-87fa-90f3d70bd261"

function event(self, event)
    local hero = kagami.find("hero")
    if event.kind == "contact" and event.phase == "Enter" and event.id == hero then
        kagami.load_level(STUDY, { keep = { hero } })
    end
end
