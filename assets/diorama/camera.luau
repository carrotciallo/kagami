-- SPDX-License-Identifier: Apache-2.0
-- Turns the view with the right stick, and switches to the camera behind the hero and back.
-- ScriptState: 1 the yaw it turns to.
local TURN_AXIS, VIEW = 2, 3 -- Slots of apps/diorama.
local SPEED = 1.8

function tick(self)
    local yaw = kagami.get(self, "ScriptState").values[1] - kagami.axis(TURN_AXIS) * SPEED * kagami.dt
    kagami.set(self, "ScriptState", { values = { yaw, 0, 0, 0, 0, 0, 0, 0 } })
    kagami.set(self, "CameraRig", { yaw = yaw })
    if kagami.pressed(VIEW) then
        local chase = kagami.find("chase")
        kagami.set(chase, "VirtualCamera", { active = 1 - kagami.get(chase, "VirtualCamera").active })
    end
end
