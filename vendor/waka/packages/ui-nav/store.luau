--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-nav: Deterministic screen stack and modal stack state machine.

export type NavEntry = {
	id: string,
	params: { [string]: any }?,
	savedFocusId: number?,
}

export type NavState = {
	screens: { NavEntry },
	modals: { NavEntry },
	version: number,
}

export type NavController = {
	getState: () -> NavState,
	subscribe: ((NavState) -> ()) -> () -> (),
	push: (string, { [string]: any }?) -> (),
	pop: () -> boolean,
	replace: (string, { [string]: any }?) -> (),
	reset: (string, { [string]: any }?) -> (),
	openModal: (string, { [string]: any }?, number?) -> (),
	closeModal: () -> NavEntry?,
	closeAllModals: () -> (),
	handleBack: () -> boolean,
	topScreen: () -> NavEntry?,
	topModal: () -> NavEntry?,
	screenDepth: () -> number,
	modalDepth: () -> number,
}

local function cloneEntries(src: { NavEntry }): { NavEntry }
	local out: { NavEntry } = {}
	for i = 1, #src do
		out[i] = src[i]
	end
	return out
end

local function createNavStore(initialScreen: string, initialParams: { [string]: any }?): NavController
	local state: NavState = {
		screens = { { id = initialScreen, params = initialParams } },
		modals = {},
		version = 1,
	}
	local listeners: { (NavState) -> () } = {}

	local function notify(nextState: NavState)
		state = nextState
		for i = 1, #listeners do
			listeners[i](state)
		end
	end

	local api = {} :: any

	function api.getState(): NavState
		return state
	end

	function api.subscribe(fn: (NavState) -> ()): () -> ()
		table.insert(listeners, fn)
		return function()
			for i = 1, #listeners do
				if listeners[i] == fn then
					table.remove(listeners, i)
					return
				end
			end
		end
	end

	function api.push(screenId: string, params: { [string]: any }?)
		local nextScreens = cloneEntries(state.screens)
		table.insert(nextScreens, { id = screenId, params = params })
		notify({
			screens = nextScreens,
			modals = state.modals,
			version = state.version + 1,
		})
	end

	function api.pop(): boolean
		if #state.screens <= 1 then
			return false
		end
		local nextScreens = cloneEntries(state.screens)
		table.remove(nextScreens)
		notify({
			screens = nextScreens,
			modals = state.modals,
			version = state.version + 1,
		})
		return true
	end

	function api.replace(screenId: string, params: { [string]: any }?)
		local nextScreens = cloneEntries(state.screens)
		if #nextScreens == 0 then
			nextScreens[1] = { id = screenId, params = params }
		else
			nextScreens[#nextScreens] = { id = screenId, params = params }
		end
		notify({
			screens = nextScreens,
			modals = state.modals,
			version = state.version + 1,
		})
	end

	function api.reset(screenId: string, params: { [string]: any }?)
		notify({
			screens = { { id = screenId, params = params } },
			modals = {},
			version = state.version + 1,
		})
	end

	function api.openModal(modalId: string, params: { [string]: any }?, savedFocusId: number?)
		local nextModals = cloneEntries(state.modals)
		table.insert(nextModals, {
			id = modalId,
			params = params,
			savedFocusId = savedFocusId,
		})
		notify({
			screens = state.screens,
			modals = nextModals,
			version = state.version + 1,
		})
	end

	function api.closeModal(): NavEntry?
		if #state.modals == 0 then
			return nil
		end
		local nextModals = cloneEntries(state.modals)
		local removed = table.remove(nextModals)
		notify({
			screens = state.screens,
			modals = nextModals,
			version = state.version + 1,
		})
		return removed
	end

	function api.closeAllModals()
		if #state.modals == 0 then
			return
		end
		notify({
			screens = state.screens,
			modals = {},
			version = state.version + 1,
		})
	end

	-- Back action closes topmost modal first; otherwise pops screen if depth > 1.
	function api.handleBack(): boolean
		if #state.modals > 0 then
			api.closeModal()
			return true
		end
		return api.pop()
	end

	function api.topScreen(): NavEntry?
		return state.screens[#state.screens]
	end

	function api.topModal(): NavEntry?
		return state.modals[#state.modals]
	end

	function api.screenDepth(): number
		return #state.screens
	end

	function api.modalDepth(): number
		return #state.modals
	end

	return api :: NavController
end

return {
	createNavStore = createNavStore,
}
