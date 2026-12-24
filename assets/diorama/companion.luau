-- SPDX-License-Identifier: Apache-2.0
-- Follows the hero along the navmesh. ScriptState: 1 the speed that its clips show.
local SCALE = 0.6 -- Of the hero, for whom the clips were made.
local WALK, RUN, ACCELERATION = 0.9, 2.3, 6
local NEAR, LEASH = 1.1, 1.9 -- Where it stops, and where it sets off again.

function tick(self)
    local goal = kagami.get(kagami.find("hero"), "Transform").position
    local position = kagami.get(self, "Transform").position
    local x, z = goal[1] - position[1], goal[3] - position[3]
    local distance = math.sqrt(x * x + z * z)
    kagami.set(self, "NavAgent", {
        active = 1,
        goal = goal,
        speed = math.clamp(distance - 0.6, WALK, RUN),
        stopDistance = kagami.get(self, "NavAgent").status == "Arrived" and LEASH or NEAR,
    })

    local velocity = kagami.get(self, "CharacterInput").velocity
    local shown = kagami.get(self, "ScriptState").values[1]
    local change = ACCELERATION * kagami.dt
    shown += math.clamp(math.sqrt(velocity[1] ^ 2 + velocity[3] ^ 2) - shown, -change, change)
    kagami.animate(self, { speed = shown / SCALE })
    kagami.set(self, "ScriptState", { values = { shown, 0, 0, 0, 0, 0, 0, 0 } })
end
