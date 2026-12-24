-- SPDX-License-Identifier: Apache-2.0
-- Walks by the root motion of its clips, along what the camera shows as up and right.
-- ScriptState: 1 speed, 2 heading, 3 ticks in the air, 4 seconds of the reach for the bell.
local MOVE_X, MOVE_Y = 0, 1 -- Axis slots of apps/diorama.
local JUMP, RUN, USE = 0, 1, 2 -- Button slots.
local WALK, SPRINT, ACCELERATION, TURN = 1.4, 3.6, 9, 11
local JUMP_SPEED = 4.4
local RING, REACH = 0.4, 1.1 -- Seconds after which the hand is at the bell and back.
local STEP = "b0730a98-ea0c-5dee-8f5b-6b758caf8dc4"

local function wrap(angle)
    return (angle + math.pi) % (2 * math.pi) - math.pi
end

local function busy()
    local director = kagami.find("director")
    return director ~= nil and kagami.get(director, "ScriptState").values[4] ~= 0
end

--- The bell, when it is within reach.
local function bell(position)
    local id = kagami.find("bell")
    if id == nil then
        return nil
    end
    local at = kagami.get(id, "Transform").position
    local x, z = at[1] - position[1], at[3] - position[3]
    return x * x + z * z < 1 and id or nil, math.atan2(-x, -z)
end

function event(self, event)
    if event.kind == "animation" and event.name == "step" then
        local loud = kagami.get(self, "ScriptState").values[1] > 2
        local position = kagami.get(self, "Transform").position
        kagami.play_sound(STEP, { position = position, gain = loud and 1 or 0.6 })
    end
end

function tick(self)
    local values = kagami.get(self, "ScriptState").values
    local position = kagami.get(self, "Transform").position
    local speed, heading, airborne, reach = values[1], values[2], values[3], values[4]
    local free = reach == 0 and not busy()

    local wanted = 0
    if free then
        local x, y = kagami.axis(MOVE_X), kagami.axis(MOVE_Y)
        local tilt = math.min(1, math.sqrt(x * x + y * y))
        if tilt > 0.1 then
            local rotation = kagami.get(kagami.find("camera"), "CameraRig").yaw
            local turn = wrap(rotation + math.atan2(-x, y) - heading)
            heading = wrap(heading + math.clamp(turn, -TURN * kagami.dt, TURN * kagami.dt))
            wanted = tilt * (kagami.held(RUN) and SPRINT or WALK)
        end
    end
    local change = ACCELERATION * kagami.dt
    speed += math.clamp(wanted - speed, -change, change)

    local grounded = kagami.character(self).ground == "OnGround"
    if grounded and airborne > 12 then
        kagami.play_sound(STEP, { position = position, pitch = 0.8 })
    end
    airborne = grounded and 0 or airborne + 1
    local jump = free and grounded and kagami.pressed(JUMP)

    local target, facing = bell(position)
    if free and grounded and target ~= nil and kagami.pressed(USE) then
        reach = kagami.dt
    elseif reach > 0 then
        heading = wrap(heading + math.clamp(wrap(facing - heading), -TURN * kagami.dt, TURN * kagami.dt))
        if reach < RING and reach + kagami.dt >= RING then
            kagami.send(target, "ring")
        end
        reach += kagami.dt
        if reach > REACH then
            reach = 0
        end
    end
    local hand = kagami.find("reach")
    if hand ~= nil then
        local weight = reach < RING and reach / RING or (REACH - reach) / (REACH - RING)
        weight = weight * weight * (3 - 2 * weight)
        kagami.set(hand, "IkTarget", { model = self, weight = weight })
    end

    -- A few ticks without ground are a step down, not a fall.
    kagami.animate(self, { speed = speed, air = (jump or airborne > 5) and 1 or 0 })
    kagami.set(self, "CharacterInput", {
        facing = { -math.sin(heading), 0, -math.cos(heading) },
        jumpSpeed = jump and JUMP_SPEED or 0,
    })
    kagami.set(self, "ScriptState", { values = { speed, heading, airborne, reach, 0, 0, 0, 0 } })
    if position[2] < -5 then
        kagami.send(kagami.find("director"), "fell")
    end
end
