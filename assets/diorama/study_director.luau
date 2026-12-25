-- SPDX-License-Identifier: Apache-2.0
-- Directs the study: the bell turns the lamps on.
-- ScriptState, which the UI shows: 1 lights found, 2 lights there are, 3 whether the status shows,
-- 4 whether the hero has to wait, 5 whether the closing card shows, 6 to 8 which goal shows. All are 0
-- before the first tick.
local RESTART = 4 -- Button slot of apps/diorama.
local GARDEN = "9564f170-623a-5180-8cb9-b7c8d317760f"
local ENTRANCE = { -1.5, 0, 3.2 }
local DIM, BRIGHT = 14, 420 -- Candela. The lamps start DIM.
local RATE = 6 -- How fast they brighten, per second and as a part of what they have: 0.6 s to BRIGHT.

--- Shows how the lamps go on.
local function finish(self, values)
    kagami.set(self, "Sequence", { time = 0, playing = 1 })
    kagami.mix({ music = 1 })
    values[3], values[4], values[5], values[8] = 0, 1, 0, 0
end

--- The intensity of a lamp one tick later. No powers: they differ in the last bit between systems.
local function brighter(intensity)
    return math.min(intensity * (1 + RATE * kagami.dt), BRIGHT)
end

--- Takes the lamps that have left DIM further. Their intensity is all there is to save.
local function fade()
    for i = 1, 3 do
        local lamp = kagami.find("lamp " .. i)
        local intensity = kagami.get(lamp, "Light").intensity
        if intensity > DIM and intensity < BRIGHT then
            kagami.set(lamp, "Light", { intensity = brighter(intensity) })
        end
    end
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
        kagami.set(kagami.find("lamp " .. event.value), "Light", { intensity = brighter(DIM) })
    elseif event.name == "ended" then
        values[4], values[5] = 0, 1
    elseif event.name == "fell" then
        kagami.teleport(kagami.find("hero"), { position = ENTRANCE })
    end
    kagami.set(self, "ScriptState", { values = values })
end

function tick(self)
    fade()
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
