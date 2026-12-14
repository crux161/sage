--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-nav: Declarative screen stack, modal stack, and focus trap.

local Store = require("./store")
local Context = require("./context")

export type NavEntry = Store.NavEntry
export type NavState = Store.NavState
export type NavController = Store.NavController
export type NavContextValue = Context.NavContextValue

return {
	createNavStore = Store.createNavStore,
	NavContext = Context.NavContext,
	NavProvider = Context.NavProvider,
	useNav = Context.useNav,
	FocusTrap = Context.FocusTrap,
	ScreenHost = Context.ScreenHost,
}
