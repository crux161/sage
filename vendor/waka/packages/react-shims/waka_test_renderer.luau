--!strict
-- SPDX-License-Identifier: Apache-2.0
-- U0 Headless Test Renderer over vendored jsdotlua/react-lua v17.2.1.
-- Enforces Waka's U0 contracts:
--   * Tick-clock only (os.clock shim)
--   * Synchronous single-tick commits (time slicing off via flushSync)
--   * Deterministic mutation trace & tree serialization
--   * Zero DOM/Roblox globals

local React = require("@pkg/@jsdotlua/react")
local initializeReconciler = require("@pkg/@jsdotlua/react-reconciler")

export type HostNode = {
	id: number,
	type: string,
	props: { [string]: any },
	children: { HostNode },
	parent: HostNode?,
}

export type Container = {
	id: number,
	children: { HostNode },
	trace: { string },
	nextId: number,
	commits: number,
}

local function formatProps(props: { [string]: any }): string
	local keys = {}
	for k in pairs(props) do
		if k ~= "children" then
			table.insert(keys, tostring(k))
		end
	end
	table.sort(keys)
	local parts = {}
	for i = 1, #keys do
		local k = keys[i]
		local v = props[k]
		table.insert(parts, k .. "=" .. tostring(v))
	end
	return table.concat(parts, ",")
end

local function cloneCleanProps(props: { [string]: any }): { [string]: any }
	local out: { [string]: any } = {}
	for k, v in pairs(props) do
		if k ~= "children" then
			out[k] = v
		end
	end
	return out
end

local function removeChildFrom(list: { HostNode }, child: HostNode)
	for i = 1, #list do
		if list[i] == child then
			table.remove(list, i)
			return
		end
	end
end

local function insertBeforeIn(list: { HostNode }, child: HostNode, beforeChild: HostNode)
	removeChildFrom(list, child)
	for i = 1, #list do
		if list[i] == beforeChild then
			table.insert(list, i, child)
			return
		end
	end
	table.insert(list, child)
end

local activeContainer: Container? = nil

local HostConfig: { [string]: any } = {
	supportsMutation = true,
	supportsPersistence = false,
	supportsHydration = false,
	isPrimaryRenderer = true,

	noTimeout = -1,
	now = function(): number
		return os.clock() * 1000
	end,

	getRootHostContext = function(_rootContainer: Container)
		return {}
	end,
	getChildHostContext = function(parentHostContext: any, _type: string, _rootContainer: Container)
		return parentHostContext
	end,
	getPublicInstance = function(instance: HostNode)
		return instance
	end,
	shouldSetTextContent = function(_type: string, _props: { [string]: any }): boolean
		return false
	end,

	prepareForCommit = function(container: Container)
		activeContainer = container
		return nil
	end,
	resetAfterCommit = function(container: Container)
		container.commits += 1
		table.insert(container.trace, "COMMIT#" .. tostring(container.commits))
	end,
	clearContainer = function(container: Container)
		table.clear(container.children)
	end,

	createInstance = function(nodeType: string, props: { [string]: any }, rootContainer: Container, _hostContext: any, _internalHandle: any): HostNode
		rootContainer.nextId += 1
		local node: HostNode = {
			id = rootContainer.nextId,
			type = nodeType,
			props = cloneCleanProps(props),
			children = {},
			parent = nil,
		}
		table.insert(rootContainer.trace, "CREATE:" .. tostring(node.id) .. ":" .. nodeType .. "(" .. formatProps(node.props) .. ")")
		return node
	end,

	createTextInstance = function(text: string, rootContainer: Container, _hostContext: any, _internalHandle: any): HostNode
		rootContainer.nextId += 1
		local node: HostNode = {
			id = rootContainer.nextId,
			type = "#text",
			props = { text = text },
			children = {},
			parent = nil,
		}
		table.insert(rootContainer.trace, "CREATE_TEXT:" .. tostring(node.id) .. ":" .. text)
		return node
	end,

	appendInitialChild = function(parent: HostNode, child: HostNode)
		child.parent = parent
		table.insert(parent.children, child)
		if activeContainer then
			table.insert(activeContainer.trace, "APPEND_INIT:" .. tostring(parent.id) .. "<-" .. tostring(child.id))
		end
	end,

	finalizeInitialChildren = function(_instance: HostNode, _type: string, _props: { [string]: any }, _rootContainer: Container, _hostContext: any): boolean
		return false
	end,

	prepareUpdate = function(_instance: HostNode, _type: string, oldProps: { [string]: any }, newProps: { [string]: any }, _rootContainer: Container, _hostContext: any): any
		local changed = false
		for k, v in pairs(newProps) do
			if k ~= "children" and oldProps[k] ~= v then
				changed = true
				break
			end
		end
		if not changed then
			for k in pairs(oldProps) do
				if k ~= "children" and newProps[k] == nil then
					changed = true
					break
				end
			end
		end
		if changed then
			return cloneCleanProps(newProps)
		end
		return nil
	end,

	commitUpdate = function(instance: HostNode, updatePayload: { [string]: any }, _type: string, _oldProps: { [string]: any }, _newProps: { [string]: any }, _internalHandle: any)
		instance.props = updatePayload
		if activeContainer then
			table.insert(activeContainer.trace, "UPDATE:" .. tostring(instance.id) .. ":" .. instance.type .. "(" .. formatProps(instance.props) .. ")")
		end
	end,

	commitTextUpdate = function(textInstance: HostNode, _oldText: string, newText: string)
		textInstance.props.text = newText
		if activeContainer then
			table.insert(activeContainer.trace, "UPDATE_TEXT:" .. tostring(textInstance.id) .. ":" .. newText)
		end
	end,

	appendChild = function(parent: HostNode, child: HostNode)
		removeChildFrom(parent.children, child)
		child.parent = parent
		table.insert(parent.children, child)
		if activeContainer then
			table.insert(activeContainer.trace, "APPEND:" .. tostring(parent.id) .. "<-" .. tostring(child.id))
		end
	end,

	appendChildToContainer = function(container: Container, child: HostNode)
		removeChildFrom(container.children, child)
		child.parent = nil
		table.insert(container.children, child)
		table.insert(container.trace, "APPEND_ROOT:" .. tostring(child.id))
	end,

	insertBefore = function(parent: HostNode, child: HostNode, beforeChild: HostNode)
		child.parent = parent
		insertBeforeIn(parent.children, child, beforeChild)
		if activeContainer then
			table.insert(activeContainer.trace, "INSERT_BEFORE:" .. tostring(parent.id) .. ":" .. tostring(child.id) .. "<" .. tostring(beforeChild.id))
		end
	end,

	insertInContainerBefore = function(container: Container, child: HostNode, beforeChild: HostNode)
		child.parent = nil
		insertBeforeIn(container.children, child, beforeChild)
		table.insert(container.trace, "INSERT_ROOT_BEFORE:" .. tostring(child.id) .. "<" .. tostring(beforeChild.id))
	end,

	removeChild = function(parent: HostNode, child: HostNode)
		removeChildFrom(parent.children, child)
		child.parent = nil
		if activeContainer then
			table.insert(activeContainer.trace, "REMOVE:" .. tostring(parent.id) .. "x" .. tostring(child.id))
		end
	end,

	removeChildFromContainer = function(container: Container, child: HostNode)
		removeChildFrom(container.children, child)
		child.parent = nil
		table.insert(container.trace, "REMOVE_ROOT:" .. tostring(child.id))
	end,

	commitMount = function() end,
	resetTextContent = function() end,
	hideInstance = function() end,
	hideTextInstance = function() end,
	unhideInstance = function() end,
	unhideTextInstance = function() end,
	preparePortalMount = function() end,
	scheduleTimeout = function(fn: (...any) -> (), delayMs: number): number
		return task.delay((delayMs or 0) / 1000.0, fn) :: number
	end,
	cancelTimeout = function(id: any)
		task.cancel(id)
	end,
}

local Reconciler = initializeReconciler(HostConfig)

local function dumpNode(node: HostNode, indent: string, lines: { string })
	table.insert(lines, indent .. "<" .. node.type .. " " .. formatProps(node.props) .. ">")
	for i = 1, #node.children do
		dumpNode(node.children[i], indent .. "  ", lines)
	end
end

local function countNodes(list: { HostNode }): number
	local total = 0
	for i = 1, #list do
		total += 1 + countNodes(list[i].children)
	end
	return total
end

local function createRoot()
	local container: Container = {
		id = 0,
		children = {},
		trace = {},
		nextId = 0,
		commits = 0,
	}
	-- LegacyRoot (tag = 0) + flushSync => deterministic single-tick commits, time slicing off.
	local fiberRoot = Reconciler.createContainer(container, 0, false, nil)

	local api: { [string]: any } = {}

	function api.render(element: any)
		activeContainer = container
		Reconciler.flushSync(function()
			Reconciler.updateContainer(element, fiberRoot, nil, nil)
		end)
		if Reconciler.flushPassiveEffects then
			Reconciler.flushPassiveEffects()
		end
	end

	function api.unmount()
		activeContainer = container
		Reconciler.flushSync(function()
			Reconciler.updateContainer(nil, fiberRoot, nil, nil)
		end)
		if Reconciler.flushPassiveEffects then
			Reconciler.flushPassiveEffects()
		end
	end

	function api.getTrace(): string
		return table.concat(container.trace, "\n")
	end

	function api.clearTrace()
		table.clear(container.trace)
	end

	function api.dumpTree(): string
		local lines = {}
		for i = 1, #container.children do
			dumpNode(container.children[i], "", lines)
		end
		return table.concat(lines, "\n")
	end

	function api.getNodeCount(): number
		return countNodes(container.children)
	end

	function api.getCommitCount(): number
		return container.commits
	end

	return api
end

-- Representative Mission Demo HUD workload for U0 deterministic commit & budget spike
local function runMissionHudSpike()
	local effectMounts = 0
	local effectCleanups = 0

	local function ObjectiveRow(props: { id: string, label: string, done: boolean })
		React.useEffect(function()
			effectMounts += 1
			return function()
				effectCleanups += 1
			end
		end, { props.id })

		return React.createElement("Label", {
			text = (if props.done then "[x] " else "[ ] ") .. props.label,
			tone = if props.done then "complete" else "active",
		})
	end

	local function MissionHud(props: {
		hp: number,
		maxHp: number,
		alert: string,
		objectives: { { guid: string, label: string, done: boolean } },
	})
		local rows: { [string]: any } = {}
		for i = 1, #props.objectives do
			local obj = props.objectives[i]
			-- Keyed by SageGuid (derived state rule, DR-W-0015)
			rows[obj.guid] = React.createElement(ObjectiveRow, {
				key = obj.guid,
				id = obj.guid,
				label = obj.label,
				done = obj.done,
			})
		end

		return React.createElement("Panel", {
			x = 8,
			y = 8,
			w = 304,
			h = 96,
			theme = props.alert,
		}, {
			hpBar = React.createElement("ProgressBar", {
				value = props.hp,
				max = props.maxHp,
			}),
			status = React.createElement("Label", {
				text = "Alert: " .. props.alert,
			}),
			list = React.createElement("Panel", {
				x = 0,
				y = 28,
				w = 288,
				h = 60,
			}, rows),
		})
	end

	local root = createRoot()

	-- Commit 1: Initial mount (3 keyed objectives)
	local state1 = {
		hp = 100,
		maxHp = 100,
		alert = "calm",
		objectives = {
			{ guid = "0001-0001", label = "Find Vault Key", done = false },
			{ guid = "0001-0002", label = "Avoid Patrol", done = false },
			{ guid = "0001-0003", label = "Open Exit", done = false },
		},
	}
	root.render(React.createElement(MissionHud, state1))
	local treeAfterMount = root.dumpTree()

	-- Commit 2: State update (damage + complete key objective + reorder)
	local state2 = {
		hp = 75,
		maxHp = 100,
		alert = "caution",
		objectives = {
			{ guid = "0001-0002", label = "Avoid Patrol", done = false },
			{ guid = "0001-0001", label = "Find Vault Key", done = true },
			{ guid = "0001-0003", label = "Open Exit", done = false },
		},
	}
	root.render(React.createElement(MissionHud, state2))

	-- Commit 3: Remove completed objective & add escape objective (keyed unmount + mount)
	local state3 = {
		hp = 60,
		maxHp = 100,
		alert = "escape",
		objectives = {
			{ guid = "0001-0003", label = "Open Exit", done = true },
			{ guid = "0001-0004", label = "Reach Beach Dock", done = false },
		},
	}
	root.render(React.createElement(MissionHud, state3))
	local treeAfterUpdates = root.dumpTree()
	local nodesBeforeUnmount = root.getNodeCount()

	-- Commit 4: Full unmount (all nodes removed, all effect cleanups fired)
	root.unmount()
	local nodesAfterUnmount = root.getNodeCount()
	local primaryEffectMounts = effectMounts
	local primaryEffectCleanups = effectCleanups

	-- Commit 5: Re-derive state3 from scratch (simulating Tier A snapshot restore -> identical tree!)
	local restoredRoot = createRoot()
	restoredRoot.render(React.createElement(MissionHud, state3))
	local treeAfterRestore = restoredRoot.dumpTree()
	restoredRoot.unmount()

	return {
		trace = root.getTrace(),
		treeAfterMount = treeAfterMount,
		treeAfterUpdates = treeAfterUpdates,
		treeAfterRestore = treeAfterRestore,
		restoreMatches = (treeAfterUpdates == treeAfterRestore),
		nodesBeforeUnmount = nodesBeforeUnmount,
		nodesAfterUnmount = nodesAfterUnmount,
		commits = root.getCommitCount(),
		effectMounts = primaryEffectMounts,
		effectCleanups = primaryEffectCleanups,
	}
end

return {
	React = React,
	Reconciler = Reconciler,
	createRoot = createRoot,
	runMissionHudSpike = runMissionHudSpike,
}
