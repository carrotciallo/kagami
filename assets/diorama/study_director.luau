-- SPDX-License-Identifier: Apache-2.0
-- Directs the study: the bell turns the lamps on.
-- ScriptState, which the UI shows: 1 lights found, 2 lights there are, 3 whether the status shows,
-- 4 whether the hero has to wait, 5 whether the closing card shows, 6 to 8 which goal shows. All are 0
-- before the first tick.
local RESTART = 4 -- Button slot of apps/diorama.
local GARDEN = "9564f170-623a-5180-8cb9-b7c8d317760f"
local ENTRANCE = { -1.5, 0, 3.2 }
local BRIGHT = 420 -- Candela.

--- Shows how the lamps go on.
local function finish(self, values)
    kagami.set(self, "Sequence", { time = 0, playing = 1 })
    kagami.mix({ music = 1 })
    values[3], values[4], values[5], values[8] = 0, 1, 0, 0
end

local function lit()
    return kagami.get(kagami.find("lamp 1"), "Light").intensity == BRIGHT
end

function event(self, event)
    local values = kagami.get(self, "ScriptState").values
    if event.kind ~= "message" then
        return
    elseif event.name == "rung" and values[8] == 1 then
        finish(self, values)
    elseif event.name == "light" then
        kagami.set(kagami.find("lamp " .. event.value), "Light", { intensity = BRIGHT })
    elseif event.name == "ended" then
        values[4], values[5] = 0, 1
    elseif event.name == "fell" then
        kagami.teleport(kagami.find("hero"), { position = ENTRANCE })
    end
    kagami.set(self, "ScriptState", { values = values })
end

function tick(self)
    local values = kagami.get(self, "ScriptState").values
    if values[2] == 0 then
        kagami.set(self, "ScriptState", { values = { 3, 3, 1, 0, 0, 0, 0, 1 } })
        -- Those who came along from the garden are where its exit is.
        kagami.teleport(kagami.find("hero"), { position = ENTRANCE })
        kagami.teleport(kagami.find("companion"), { position = { -2.4, 0, 3.8 } })
    elseif values[8] == 0 and not lit() and kagami.get(self, "Sequence").playing == 0 then
        -- A saved game knows that the bell rang, but not the lamps.
        finish(self, values)
        kagami.set(self, "ScriptState", { values = values })
    end
    if kagami.pressed(RESTART) then
        kagami.load_level(GARDEN)
    end
end
