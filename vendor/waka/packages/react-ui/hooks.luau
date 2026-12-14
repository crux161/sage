--!strict
-- SPDX-License-Identifier: Apache-2.0
-- Waka U1 Hooks: useTask (component-owned structured concurrency cancelled on unmount)
-- and SageUiEventKind constants (DR-W-0015 / DR-W-0019).

local React = require("@pkg/@jsdotlua/react")

local EventKind = {
	NONE = 0,
	CLICK = 1,
	HOVER_ENTER = 2,
	HOVER_EXIT = 3,
	FOCUS_GAIN = 4,
	FOCUS_LOSS = 5,
	TOGGLE_CHANGE = 6,
	SLIDER_CHANGE = 7,
	SCROLL = 8,
}

-- Spawns a real Waka scheduler fiber owned by the mounted React component.
-- When the component unmounts or any dependency changes, the fiber is cancelled
-- immediately via task.cancel_fiber (cancelling child sync/race/branch arms,
-- cancelling native waits, and unwinding all defer blocks in LIFO order).
local function useTask(fn: () -> (), deps: { any }?)
	React.useEffect(function()
		local fiberId = task.spawn_fiber(fn)
		return function()
			if fiberId ~= nil and fiberId ~= 0 then
				task.cancel_fiber(fiberId)
			end
		end
	end, deps)
end

-- Spawns a Waka-dialect @suspends module function (with full sync/race/branch/defer
-- structured concurrency) by module + export name, owned by this component.
local function useWakaTask(moduleName: string?, fnName: string?, deps: { any }?)
	React.useEffect(function()
		local fiberId: number = 0
		if moduleName ~= nil and moduleName ~= "" then
			fiberId = task.spawn_fiber(moduleName, fnName)
		end
		return function()
			if fiberId ~= 0 then
				task.cancel_fiber(fiberId)
			end
		end
	end, deps)
end

return {
	EventKind = EventKind,
	useTask = useTask,
	useWakaTask = useWakaTask,
}
