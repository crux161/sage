--!strict
-- SPDX-License-Identifier: Apache-2.0
-- Waka U1 Production Reconciler over SAGE Ω17 Retained Flexbox sage_ui (.wakabind).
-- Enforces DR-W-0015 & DR-W-0019:
--   * Synchronous single-tick commits (time slicing off via flushSync + flushPassiveEffects)
--   * Derived state only (clearContainer wipes sage_ui; re-render reproduces identical tree)
--   * Zero re-entry: UI interactions arrive via sage.ui.event_* on tick, routed by dispatchEvents()
--   * Recursive cleanup of native widget IDs and handler maps on unmount (0 leaks)

local React = require("@pkg/@jsdotlua/react")
local initializeReconciler = require("@pkg/@jsdotlua/react-reconciler")
local sage = require("@sage")
local Hooks = require("./hooks")

local EventKind = Hooks.EventKind

export type ColorRGBA = { number }

export type UiHost = {
	create_panel: (number, number, number, number) -> number,
	create_label: (number, number, number, string) -> number,
	create_progress_bar: (number, number, number, number, number) -> number,
	create_button: (number, number, number, number, string) -> number,
	create_toggle: (number, number, number, number, string, boolean) -> number,
	create_slider: (number, number, number, number, string, number, number, number) -> number,
	remove: (number) -> (),
	clear: () -> (),
	append_child: (number, number) -> (),
	insert_before: (number, number, number) -> (),
	remove_child: (number, number) -> (),
	set_visible: (number, boolean) -> (),
	set_rect: (number, number, number, number, number) -> (),
	set_text: (number, string) -> (),
	set_color: (number, number, number, number, number, number) -> (),
	set_value: (number, number) -> (),
	get_value: (number) -> number,
	set_layout: (number, string, string, string, string, number) -> (),
	set_sizing: (number, string, number, string, number, number, number) -> (),
	set_bounds: (number, number, number, number, number, boolean) -> (),
	set_padding: (number, number, number, number, number) -> (),
	set_clip_scroll: (number, boolean, number, number) -> (),
	set_focusable: (number, boolean) -> (),
	set_focus: (number) -> (),
	get_focus: () -> number,
	event_count: () -> number,
	event_kind: (number) -> number,
	event_widget: (number) -> number,
	event_value: (number) -> number,
}

export type HostNode = {
	id: number,
	kind: string,
	props: { [string]: any },
	children: { HostNode },
}

export type UiContainer = {
	ui: UiHost,
	byId: { [number]: HostNode },
	roots: { HostNode },
	commits: number,
}

local function colorEqual(a: any, b: any): boolean
	if a == b then
		return true
	end
	if type(a) ~= "table" or type(b) ~= "table" then
		return false
	end
	return a[1] == b[1] and a[2] == b[2] and a[3] == b[3] and a[4] == b[4]
end

local function numOr(v: any, fallback: number): number
	return if type(v) == "number" then v else fallback
end

local function strOr(v: any, fallback: string): string
	return if type(v) == "string" then v else fallback
end

local function boolOr(v: any, fallback: boolean): boolean
	return if type(v) == "boolean" then v else fallback
end

local function resolveColor0(kind: string, p: { [string]: any }): ColorRGBA?
	if kind == "Label" then
		return (p.fg or p.color) :: ColorRGBA?
	elseif kind == "Slider" then
		return (p.track or p.bg or p.color) :: ColorRGBA?
	end
	return (p.bg or p.color) :: ColorRGBA?
end

local function resolveColor1(kind: string, p: { [string]: any }): ColorRGBA?
	if kind == "Panel" then
		return (p.border or p.color2) :: ColorRGBA?
	elseif kind == "Button" then
		return (p.hoverBg or p.color2) :: ColorRGBA?
	elseif kind == "Toggle" then
		return (p.activeBg or p.fill or p.color2) :: ColorRGBA?
	elseif kind == "ProgressBar" or kind == "Slider" then
		return (p.fill or p.color2) :: ColorRGBA?
	end
	return p.color2 :: ColorRGBA?
end

local function resolvePadding(p: { [string]: any }): (number, number, number, number)
	local base = numOr(p.pad, 0)
	local px = if type(p.padX) == "number" then p.padX else base
	local py = if type(p.padY) == "number" then p.padY else base
	return numOr(p.padLeft, px), numOr(p.padTop, py), numOr(p.padRight, px), numOr(p.padBottom, py)
end

local function hasLayoutProps(p: { [string]: any }): boolean
	return p.mode ~= nil or p.dir ~= nil or p.justify ~= nil or p.align ~= nil or p.gap ~= nil
end

local function resolveLayoutTuple(p: { [string]: any }): (string, string, string, string, number)
	local mode = strOr(p.mode, if (p.dir ~= nil or p.justify ~= nil or p.align ~= nil or p.gap ~= nil) then "flex" else "manual")
	local dir = strOr(p.dir, "row")
	local justify = strOr(p.justify, "start")
	local align = strOr(p.align, "start")
	local gap = numOr(p.gap, 0)
	return mode, dir, justify, align, gap
end

local function hasSizingProps(p: { [string]: any }): boolean
	return p.wMode ~= nil or p.hMode ~= nil or p.grow ~= nil or p.shrink ~= nil
end

local function resolveSizingTuple(p: { [string]: any }): (string, number, string, number, number, number)
	local grow = numOr(p.grow, 0)
	local shrink = numOr(p.shrink, 1)
	local wMode = strOr(p.wMode, if grow > 0 and p.w == nil then "grow" else "fixed")
	local hMode = strOr(p.hMode, "fixed")
	local w = numOr(p.w, 0)
	local h = numOr(p.h, 0)
	return wMode, w, hMode, h, grow, shrink
end

local function hasBoundsProps(p: { [string]: any }): boolean
	return p.minW ~= nil or p.maxW ~= nil or p.minH ~= nil or p.maxH ~= nil or p.absolute ~= nil
end

local function hasPaddingProps(p: { [string]: any }): boolean
	return p.pad ~= nil or p.padX ~= nil or p.padY ~= nil
		or p.padLeft ~= nil or p.padTop ~= nil or p.padRight ~= nil or p.padBottom ~= nil
end

local function hasClipScrollProps(p: { [string]: any }): boolean
	return p.clip ~= nil or p.scrollX ~= nil or p.scrollY ~= nil
end

local function applyProps(ui: UiHost, id: number, kind: string, oldP: { [string]: any }?, newP: { [string]: any })
	local isInit = (oldP == nil)
	local prev: { [string]: any } = if oldP ~= nil then oldP else {}

	-- Rect (skip on init because create_* already passes x,y,w,h)
	if not isInit then
		local ox, oy, ow, oh = numOr(prev.x, 0), numOr(prev.y, 0), numOr(prev.w, 0), numOr(prev.h, 0)
		local nx, ny, nw, nh = numOr(newP.x, 0), numOr(newP.y, 0), numOr(newP.w, 0), numOr(newP.h, 0)
		if ox ~= nx or oy ~= ny or ow ~= nw or oh ~= nh then
			ui.set_rect(id, nx, ny, nw, nh)
		end
	end

	-- Text (skip on init because create_* already sets label/text)
	if not isInit and (kind == "Label" or kind == "Button" or kind == "Toggle" or kind == "Slider") then
		local ot = strOr(prev.text, "")
		local nt = strOr(newP.text, "")
		if ot ~= nt then
			ui.set_text(id, nt)
		end
	end

	-- Scalar value (progress / slider / toggle checked / label scale)
	if not isInit then
		if kind == "Toggle" then
			local oc = boolOr(prev.checked, false)
			local nc = boolOr(newP.checked, false)
			if oc ~= nc then
				ui.set_value(id, if nc then 1 else 0)
			end
		elseif kind == "ProgressBar" or kind == "Slider" then
			local ov = numOr(prev.value, 0)
			local nv = numOr(newP.value, 0)
			if ov ~= nv then
				ui.set_value(id, nv)
			end
		elseif kind == "Label" then
			local os = numOr(prev.scale, 1)
			local ns = numOr(newP.scale, 1)
			if os ~= ns then
				ui.set_value(id, ns)
			end
		end
	end

	-- Visibility
	local ovis = boolOr(prev.visible, true)
	local nvis = boolOr(newP.visible, true)
	if (isInit and not nvis) or (not isInit and ovis ~= nvis) then
		ui.set_visible(id, nvis)
	end

	-- Primary & secondary RGBA colors
	local oc0 = resolveColor0(kind, prev)
	local nc0 = resolveColor0(kind, newP)
	if nc0 ~= nil and (isInit or not colorEqual(oc0, nc0)) then
		ui.set_color(id, 0, numOr(nc0[1], 0), numOr(nc0[2], 0), numOr(nc0[3], 0), numOr(nc0[4], 1))
	end

	local oc1 = resolveColor1(kind, prev)
	local nc1 = resolveColor1(kind, newP)
	if nc1 ~= nil and (isInit or not colorEqual(oc1, nc1)) then
		ui.set_color(id, 1, numOr(nc1[1], 0), numOr(nc1[2], 0), numOr(nc1[3], 0), numOr(nc1[4], 1))
	end

	-- Flexbox container layout
	if (isInit and hasLayoutProps(newP)) or (not isInit and (hasLayoutProps(prev) or hasLayoutProps(newP))) then
		local om, od, oj, oa, og = resolveLayoutTuple(prev)
		local nm, nd, nj, na, ng = resolveLayoutTuple(newP)
		if isInit or om ~= nm or od ~= nd or oj ~= nj or oa ~= na or og ~= ng then
			ui.set_layout(id, nm, nd, nj, na, ng)
		end
	end

	-- Sizing & flex_grow / flex_shrink
	if (isInit and hasSizingProps(newP)) or (not isInit and (hasSizingProps(prev) or hasSizingProps(newP))) then
		local owm, ow, ohm, oh, ogr, osh = resolveSizingTuple(prev)
		local nwm, nw, nhm, nh, ngr, nsh = resolveSizingTuple(newP)
		if isInit or owm ~= nwm or ow ~= nw or ohm ~= nhm or oh ~= nh or ogr ~= ngr or osh ~= nsh then
			ui.set_sizing(id, nwm, nw, nhm, nh, ngr, nsh)
		end
	end

	-- Min/max bounds & absolute positioning
	if (isInit and hasBoundsProps(newP)) or (not isInit and (hasBoundsProps(prev) or hasBoundsProps(newP))) then
		local omnw, omxw, omnh, omxh, oab = numOr(prev.minW, 0), numOr(prev.maxW, 0), numOr(prev.minH, 0), numOr(prev.maxH, 0), boolOr(prev.absolute, false)
		local nmnw, nmxw, nmnh, nmxh, nab = numOr(newP.minW, 0), numOr(newP.maxW, 0), numOr(newP.minH, 0), numOr(newP.maxH, 0), boolOr(newP.absolute, false)
		if isInit or omnw ~= nmnw or omxw ~= nmxw or omnh ~= nmnh or omxh ~= nmxh or oab ~= nab then
			ui.set_bounds(id, nmnw, nmxw, nmnh, nmxh, nab)
		end
	end

	-- Padding
	if (isInit and hasPaddingProps(newP)) or (not isInit and (hasPaddingProps(prev) or hasPaddingProps(newP))) then
		local opl, opt, opr, opb = resolvePadding(prev)
		local npl, npt, npr, npb = resolvePadding(newP)
		if isInit or opl ~= npl or opt ~= npt or opr ~= npr or opb ~= npb then
			ui.set_padding(id, npl, npt, npr, npb)
		end
	end

	-- Clipping & scrolling
	if (isInit and hasClipScrollProps(newP)) or (not isInit and (hasClipScrollProps(prev) or hasClipScrollProps(newP))) then
		local ocl, osx, osy = boolOr(prev.clip, false), numOr(prev.scrollX, 0), numOr(prev.scrollY, 0)
		local ncl, nsx, nsy = boolOr(newP.clip, false), numOr(newP.scrollX, 0), numOr(newP.scrollY, 0)
		if isInit or ocl ~= ncl or osx ~= nsx or osy ~= nsy then
			ui.set_clip_scroll(id, ncl, nsx, nsy)
		end
	end

	-- Focusable override
	if newP.focusable ~= nil and (isInit or prev.focusable ~= newP.focusable) then
		ui.set_focusable(id, boolOr(newP.focusable, false))
	end
end

local function unregisterSubtree(container: UiContainer, node: HostNode)
	container.byId[node.id] = nil
	for i = 1, #node.children do
		unregisterSubtree(container, node.children[i])
	end
	table.clear(node.children)
end

local function removeFromList(list: { HostNode }, target: HostNode)
	for i = 1, #list do
		if list[i] == target then
			table.remove(list, i)
			return
		end
	end
end

local function insertBeforeInList(list: { HostNode }, child: HostNode, beforeChild: HostNode)
	removeFromList(list, child)
	for i = 1, #list do
		if list[i] == beforeChild then
			table.insert(list, i, child)
			return
		end
	end
	table.insert(list, child)
end

local function cloneProps(props: { [string]: any }): { [string]: any }
	local out: { [string]: any } = {}
	for k, v in pairs(props) do
		if k ~= "children" then
			out[k] = v
		end
	end
	return out
end

local activeContainer: UiContainer? = nil

local HostConfig: { [string]: any } = {
	supportsMutation = true,
	supportsPersistence = false,
	supportsHydration = false,
	isPrimaryRenderer = true,

	noTimeout = -1,
	now = function(): number
		return os.clock() * 1000
	end,

	getRootHostContext = function(_rootContainer: UiContainer)
		return {}
	end,
	getChildHostContext = function(parentHostContext: any, _type: string, _rootContainer: UiContainer)
		return parentHostContext
	end,
	getPublicInstance = function(instance: HostNode)
		return instance
	end,
	shouldSetTextContent = function(_type: string, _props: { [string]: any }): boolean
		return false
	end,

	prepareForCommit = function(container: UiContainer)
		activeContainer = container
		return nil
	end,
	resetAfterCommit = function(container: UiContainer)
		container.commits += 1
	end,
	clearContainer = function(container: UiContainer)
		for i = 1, #container.roots do
			local r = container.roots[i]
			unregisterSubtree(container, r)
			if r.id ~= 0 then
				container.ui.remove(r.id)
			end
		end
		table.clear(container.roots)
	end,

	createInstance = function(nodeType: string, props: { [string]: any }, rootContainer: UiContainer, _hostContext: any, _internalHandle: any): HostNode
		local ui = rootContainer.ui
		local x = numOr(props.x, 0)
		local y = numOr(props.y, 0)
		local w = numOr(props.w, 0)
		local h = numOr(props.h, 0)
		local id: number = 0

		if nodeType == "Panel" then
			id = ui.create_panel(x, y, w, h)
		elseif nodeType == "Label" then
			id = ui.create_label(x, y, numOr(props.scale, 1), strOr(props.text, ""))
		elseif nodeType == "ProgressBar" then
			id = ui.create_progress_bar(x, y, w, h, numOr(props.value, 0))
		elseif nodeType == "Button" then
			id = ui.create_button(x, y, w, h, strOr(props.text, ""))
		elseif nodeType == "Toggle" then
			id = ui.create_toggle(x, y, w, h, strOr(props.text, ""), boolOr(props.checked, false))
		elseif nodeType == "Slider" then
			id = ui.create_slider(x, y, w, h, strOr(props.text, ""), numOr(props.min, 0), numOr(props.max, 1), numOr(props.value, 0))
		else
			error("waka/react-ui: unsupported host component '" .. tostring(nodeType) .. "'")
		end

		local clean = cloneProps(props)
		if id ~= 0 then
			applyProps(ui, id, nodeType, nil, clean)
		end

		local node: HostNode = {
			id = id,
			kind = nodeType,
			props = clean,
			children = {},
		}
		if id ~= 0 then
			rootContainer.byId[id] = node
		end
		return node
	end,

	createTextInstance = function(text: string, rootContainer: UiContainer, _hostContext: any, _internalHandle: any): HostNode
		local id = rootContainer.ui.create_label(0, 0, 1, text)
		local node: HostNode = {
			id = id,
			kind = "Label",
			props = { text = text, scale = 1 },
			children = {},
		}
		if id ~= 0 then
			rootContainer.byId[id] = node
		end
		return node
	end,

	appendInitialChild = function(parent: HostNode, child: HostNode)
		table.insert(parent.children, child)
		if activeContainer and parent.id ~= 0 and child.id ~= 0 then
			activeContainer.ui.append_child(parent.id, child.id)
		end
	end,

	finalizeInitialChildren = function(_instance: HostNode, _type: string, _props: { [string]: any }, _rootContainer: UiContainer, _hostContext: any): boolean
		return false
	end,

	prepareUpdate = function(_instance: HostNode, _type: string, oldProps: { [string]: any }, newProps: { [string]: any }, _rootContainer: UiContainer, _hostContext: any): any
		for k, v in pairs(newProps) do
			if k ~= "children" then
				local ov = oldProps[k]
				if ov ~= v and not colorEqual(ov, v) then
					return cloneProps(newProps)
				end
			end
		end
		for k in pairs(oldProps) do
			if k ~= "children" and newProps[k] == nil then
				return cloneProps(newProps)
			end
		end
		return nil
	end,

	commitUpdate = function(instance: HostNode, updatePayload: { [string]: any }, _type: string, _oldProps: { [string]: any }, _newProps: { [string]: any }, _internalHandle: any)
		local prev = instance.props
		instance.props = updatePayload
		if activeContainer and instance.id ~= 0 then
			applyProps(activeContainer.ui, instance.id, instance.kind, prev, updatePayload)
		end
	end,

	commitTextUpdate = function(textInstance: HostNode, _oldText: string, newText: string)
		textInstance.props.text = newText
		if activeContainer and textInstance.id ~= 0 then
			activeContainer.ui.set_text(textInstance.id, newText)
		end
	end,

	appendChild = function(parent: HostNode, child: HostNode)
		removeFromList(parent.children, child)
		table.insert(parent.children, child)
		if activeContainer and parent.id ~= 0 and child.id ~= 0 then
			activeContainer.ui.append_child(parent.id, child.id)
		end
	end,

	appendChildToContainer = function(container: UiContainer, child: HostNode)
		removeFromList(container.roots, child)
		table.insert(container.roots, child)
		if child.id ~= 0 then
			container.ui.append_child(0, child.id)
		end
	end,

	insertBefore = function(parent: HostNode, child: HostNode, beforeChild: HostNode)
		insertBeforeInList(parent.children, child, beforeChild)
		if activeContainer and parent.id ~= 0 and child.id ~= 0 and beforeChild.id ~= 0 then
			activeContainer.ui.insert_before(parent.id, child.id, beforeChild.id)
		end
	end,

	insertInContainerBefore = function(container: UiContainer, child: HostNode, beforeChild: HostNode)
		insertBeforeInList(container.roots, child, beforeChild)
		if child.id ~= 0 and beforeChild.id ~= 0 then
			container.ui.insert_before(0, child.id, beforeChild.id)
		end
	end,

	removeChild = function(parent: HostNode, child: HostNode)
		removeFromList(parent.children, child)
		if activeContainer then
			unregisterSubtree(activeContainer, child)
			if child.id ~= 0 then
				activeContainer.ui.remove(child.id)
			end
		end
	end,

	removeChildFromContainer = function(container: UiContainer, child: HostNode)
		removeFromList(container.roots, child)
		unregisterSubtree(container, child)
		if child.id ~= 0 then
			container.ui.remove(child.id)
		end
	end,

	commitMount = function() end,
	resetTextContent = function() end,
	hideInstance = function(instance: HostNode)
		if activeContainer and instance.id ~= 0 then
			activeContainer.ui.set_visible(instance.id, false)
		end
	end,
	hideTextInstance = function(instance: HostNode)
		if activeContainer and instance.id ~= 0 then
			activeContainer.ui.set_visible(instance.id, false)
		end
	end,
	unhideInstance = function(instance: HostNode)
		if activeContainer and instance.id ~= 0 then
			activeContainer.ui.set_visible(instance.id, true)
		end
	end,
	unhideTextInstance = function(instance: HostNode)
		if activeContainer and instance.id ~= 0 then
			activeContainer.ui.set_visible(instance.id, true)
		end
	end,
	preparePortalMount = function() end,
	scheduleTimeout = function(fn: (...any) -> (), delayMs: number): number
		return task.delay((delayMs or 0) / 1000.0, fn) :: number
	end,
	cancelTimeout = function(id: any)
		task.cancel(id)
	end,
}

local Reconciler = initializeReconciler(HostConfig)

export type UiRoot = {
	render: (element: any) -> (),
	unmount: () -> (),
	dispatchEvents: () -> number,
	setFocus: (widgetId: number) -> (),
	getFocus: () -> number,
	getWidgetCount: () -> number,
	getCommitCount: () -> number,
	getWidgetIdByTag: (tag: string) -> number,
}

local function createRoot(opts: { ui: UiHost? }?): UiRoot
	local hostUi: UiHost = if opts ~= nil and opts.ui ~= nil then opts.ui else (sage.ui :: any)
	local container: UiContainer = {
		ui = hostUi,
		byId = {},
		roots = {},
		commits = 0,
	}
	-- LegacyRoot (tag = 0) + flushSync => deterministic single-tick commits (DR-W-0015).
	local fiberRoot = Reconciler.createContainer(container, 0, false, nil)

	local api = {} :: any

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

	-- Zero-re-entry tick event dispatcher: reads events drained from sage_ui at
	-- tick start and routes them to mounted component handlers inside flushSync.
	function api.dispatchEvents(): number
		activeContainer = container
		local ui = container.ui
		local count = ui.event_count()
		if count <= 0 then
			return 0
		end
		local handled = 0
		Reconciler.flushSync(function()
			for i = 0, count - 1 do
				local kind = ui.event_kind(i)
				local wid = ui.event_widget(i)
				local val = ui.event_value(i)
				local node = container.byId[wid]
				if node ~= nil then
					local p = node.props
					if kind == EventKind.CLICK and type(p.onClick) == "function" then
						p.onClick(wid)
						handled += 1
					elseif kind == EventKind.HOVER_ENTER and type(p.onHoverEnter) == "function" then
						p.onHoverEnter(wid)
						handled += 1
					elseif kind == EventKind.HOVER_EXIT and type(p.onHoverExit) == "function" then
						p.onHoverExit(wid)
						handled += 1
					elseif kind == EventKind.FOCUS_GAIN and type(p.onFocus) == "function" then
						p.onFocus(wid)
						handled += 1
					elseif kind == EventKind.FOCUS_LOSS and type(p.onBlur) == "function" then
						p.onBlur(wid)
						handled += 1
					elseif kind == EventKind.TOGGLE_CHANGE then
						local checked = val >= 0.5
						local fn = p.onToggle or p.onChange
						if type(fn) == "function" then
							fn(checked, wid)
							handled += 1
						end
					elseif kind == EventKind.SLIDER_CHANGE then
						local fn = p.onSlide or p.onChange
						if type(fn) == "function" then
							fn(val, wid)
							handled += 1
						end
					elseif kind == EventKind.SCROLL and type(p.onScroll) == "function" then
						p.onScroll(val, wid)
						handled += 1
					end
				end
			end
		end)
		if Reconciler.flushPassiveEffects then
			Reconciler.flushPassiveEffects()
		end
		return handled
	end

	function api.setFocus(widgetId: number)
		container.ui.set_focus(widgetId)
	end

	function api.getFocus(): number
		return container.ui.get_focus()
	end

	function api.getWidgetCount(): number
		local n = 0
		for _ in pairs(container.byId) do
			n += 1
		end
		return n
	end

	function api.getCommitCount(): number
		return container.commits
	end

	function api.getWidgetIdByTag(tag: string): number
		for id, node in pairs(container.byId) do
			if node.props.tag == tag then
				return id
			end
		end
		return 0
	end

	return api :: UiRoot
end

return {
	createRoot = createRoot,
}
