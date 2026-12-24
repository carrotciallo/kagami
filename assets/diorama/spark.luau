-- SPDX-License-Identifier: Apache-2.0
-- A light to collect. ScriptState: 1 the height it floats at, 2 its phase.
local CHIME = "e11a5c3b-caf6-5259-bce2-d9982696cb64"
local BURST = "b953fed9-d968-515f-8cfc-f23920eac349"

function event(self, event)
    if event.kind == "contact" and event.phase == "Enter" and event.id == kagami.find("hero") then
        local position = kagami.get(self, "Transform").position
        kagami.play_sound(CHIME, { position = position, minDistance = 4 })
        kagami.spawn(BURST, { position = position })
        kagami.send(kagami.find("director"), "spark")
        kagami.remove(self)
    end
end

function tick(self)
    local values = kagami.get(self, "ScriptState").values
    local position = kagami.get(self, "Transform").position
    position[2] = values[1] + 0.08 * math.sin(kagami.tick() / 20 + 2 * values[2])
    kagami.set(self, "Transform", { position = position })
end
