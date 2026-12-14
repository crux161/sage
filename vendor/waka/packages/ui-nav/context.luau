--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-nav: React NavProvider, useNav, ScreenHost, and FocusTrap over sage.ui.

local ui = require("@pkg/@waka/react-ui")
local React = ui.React
local sage = require("@sage")
local Store = require("./store")

export type NavEntry = Store.NavEntry
export type NavState = Store.NavState
export type NavController = Store.NavController

export type NavContextValue = {
	state: NavState,
	push: (string, { [string]: any }?) -> (),
	pop: () -> boolean,
	replace: (string, { [string]: any }?) -> (),
	reset: (string, { [string]: any }?) -> (),
	openModal: (string, { [string]: any }?) -> (),
	closeModal: () -> (),
	closeAllModals: () -> (),
	handleBack: () -> boolean,
	topScreen: NavEntry?,
	topModal: NavEntry?,
}

local NavContext = React.createContext(nil :: any)

local function NavProvider(props: {
	store: NavController?,
	initialScreen: string?,
	initialParams: { [string]: any }?,
	children: any,
})
	local storeRef = React.useRef(nil :: NavController?)
	if storeRef.current == nil then
		storeRef.current = if props.store ~= nil
			then props.store
			else Store.createNavStore(props.initialScreen or "main", props.initialParams)
	end
	local store = storeRef.current :: NavController
	local state, setState = React.useState(store.getState())

	React.useEffect(function()
		setState(store.getState())
		return store.subscribe(function(nextState: NavState)
			setState(nextState)
		end)
	end, { store :: any })

	local ctxValue: NavContextValue = {
		state = state,
		push = store.push,
		pop = store.pop,
		replace = store.replace,
		reset = store.reset,
		openModal = function(modalId: string, params: { [string]: any }?)
			local prevFocus = sage.ui.get_focus()
			store.openModal(modalId, params, prevFocus)
		end,
		closeModal = function()
			local removed = store.closeModal()
			if removed ~= nil and removed.savedFocusId ~= nil then
				sage.ui.set_focus(removed.savedFocusId)
			end
		end,
		closeAllModals = function()
			local first = state.modals[1]
			store.closeAllModals()
			if first ~= nil and first.savedFocusId ~= nil then
				sage.ui.set_focus(first.savedFocusId)
			end
		end,
		handleBack = function(): boolean
			if #state.modals > 0 then
				local removed = store.closeModal()
				if removed ~= nil and removed.savedFocusId ~= nil then
					sage.ui.set_focus(removed.savedFocusId)
				end
				return true
			end
			return store.pop()
		end,
		topScreen = state.screens[#state.screens],
		topModal = state.modals[#state.modals],
	}

	return React.createElement(NavContext.Provider, { value = ctxValue }, props.children)
end

local function useNav(): NavContextValue
	local ctx = React.useContext(NavContext)
	if ctx == nil then
		error("waka/ui-nav: useNav() must be called inside <NavProvider>")
	end
	return ctx :: NavContextValue
end

-- Saves the currently focused sage_ui widget on mount, optionally moves focus to
-- `initialFocusId`, and restores the previous focus target cleanly on unmount.
local function FocusTrap(props: {
	active: boolean?,
	initialFocusId: number?,
	children: any,
})
	local active = if props.active ~= nil then props.active else true
	React.useEffect(function()
		if not active then
			return function() end
		end
		local saved = sage.ui.get_focus()
		if props.initialFocusId ~= nil and props.initialFocusId ~= 0 then
			sage.ui.set_focus(props.initialFocusId)
		end
		return function()
			if saved ~= 0 then
				sage.ui.set_focus(saved)
			end
		end
	end, { active :: any, props.initialFocusId :: any })

	return React.createElement(React.Fragment, nil, props.children)
end

-- Renders the active top screen plus any stacked modals in deterministic order.
local function ScreenHost(props: {
	screens: { [string]: any },
	modals: { [string]: any }?,
	viewportW: number?,
	viewportH: number?,
})
	local nav = useNav()
	local children: { any } = {}

	local top = nav.topScreen
	if top ~= nil then
		local ScreenComp = props.screens[top.id]
		if ScreenComp ~= nil then
			table.insert(children, React.createElement(ScreenComp, {
				key = "screen:" .. top.id,
				params = top.params,
				nav = nav,
			}))
		end
	end

	if props.modals ~= nil then
		for i = 1, #nav.state.modals do
			local m = nav.state.modals[i]
			local ModalComp = props.modals[m.id]
			if ModalComp ~= nil then
				table.insert(children, React.createElement(ModalComp, {
					key = "modal:" .. tostring(i) .. ":" .. m.id,
					params = m.params,
					nav = nav,
					isTopModal = (i == #nav.state.modals),
				}))
			end
		end
	end

	local t = ui.defaultTheme.colors.transparent
	return ui.Panel {
		tag = "nav_host",
		x = 0,
		y = 0,
		w = props.viewportW or 640,
		h = props.viewportH or 400,
		mode = "manual",
		bg = t,
		border = t,
		children,
	}
end

return {
	NavContext = NavContext,
	NavProvider = NavProvider,
	useNav = useNav,
	FocusTrap = FocusTrap,
	ScreenHost = ScreenHost,
}
