-- SPDX-License-Identifier: Apache-2.0
-- Directs the garden: three lights open the door.
-- ScriptState, which the UI shows: 1 lights found, 2 lights there are, 3 whether the status shows,
-- 4 whether the hero has to wait, 5 whether the closing card shows, 6 to 8 which goal shows. All are 0
-- before the first tick.
local RESTART = 4 -- Button slot of apps/diorama.
local GARDEN = "9564f170-623a-5180-8cb9-b7c8d317760f"
local MUSIC = "15de416a-0ceb-52a7-a9a2-eedae2b306d8"
local START = { -1.5, 0, 4.2 }

--- Shows how the door sinks into the floor.
local function open(self, values)
    kagami.set(self, "Sequence", { time = 0, playing = 1 })
    values[3], values[4], values[6], values[7] = 0, 1, 0, 0
end

local function sunk()
    return kagami.get(kagami.find("door"), "Transform").position[2] < 0
end

function event(self, event)
    local values = kagami.get(self, "ScriptState").values
    if event.kind ~= "message" then
        return
    elseif event.name == "spark" then
        values[1] += 1
        if values[1] == values[2] then
            open(self, values)
        end
    elseif event.name == "ended" then
        kagami.set(kagami.find("doorway"), "NavBlocker", { active = 0 })
        values[3], values[4], values[7] = 1, 0, 1
    elseif event.name == "fell" then
        kagami.teleport(kagami.find("hero"), { position = START })
    end
    kagami.set(self, "ScriptState", { values = values })
end

function tick(self)
    local values = kagami.get(self, "ScriptState").values
    if values[2] == 0 then
        values = { 0, 3, 1, 0, 0, 1, 0, 0 }
        kagami.set(self, "ScriptState", { values = values })
    elseif values[1] == values[2] and not sunk() and kagami.get(self, "Sequence").playing == 0 then
        -- A saved game has the lights, but not the door.
        open(self, values)
        kagami.set(self, "ScriptState", { values = values })
    end
    kagami.music(MUSIC, values[1] == values[2] and "bright" or "calm")
    if kagami.pressed(RESTART) then
        kagami.load_level(GARDEN)
    end
end
