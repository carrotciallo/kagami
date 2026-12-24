-- SPDX-License-Identifier: Apache-2.0
-- A puff of particles that removes itself. ScriptState: 1 whether its timer runs.
function event(self, event)
    if event.kind == "message" then
        kagami.remove(self)
    end
end

function tick(self)
    if kagami.get(self, "ScriptState").values[1] == 0 then
        kagami.set(self, "ScriptState", { values = { 1, 0, 0, 0, 0, 0, 0, 0 } })
        kagami.send(self, "over", { delay = 0.9 })
    end
end
