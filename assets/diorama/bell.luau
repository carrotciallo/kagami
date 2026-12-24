-- SPDX-License-Identifier: Apache-2.0
local BELL = "8f401a4a-fef4-59da-952e-eb72e52af17d"

function event(self, event)
    if event.kind == "message" and event.name == "ring" then
        kagami.play_sound(BELL, { position = kagami.get(self, "Transform").position, minDistance = 4 })
        kagami.send(kagami.find("director"), "rung")
    end
end
