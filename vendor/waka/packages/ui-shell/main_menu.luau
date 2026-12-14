--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-shell: Reusable Main Menu Screen framework with level selection,
-- Continue/Best-Time summary, and integrated OK/Cancel confirmation submenu.

local ui = require("@pkg/@waka/react-ui")
local kit = require("@pkg/@waka/ui-kit")
local Confirm = require("./confirm")
local React = ui.React

export type LevelEntry = {
	id: string,
	scene: string,
	title: string,
	subtitle: string?,
	bestTimeText: string?,
	badge: string?,
}

export type MainMenuAction = {
	id: string,
	label: string,
	variant: string?,
	disabled: boolean?,
	tag: string?,
	confirm: Confirm.ConfirmRequest?,
	onClick: () -> (),
}

export type MainMenuProps = {
	tag: string?,
	title: string,
	subtitle: string?,
	version: string?,
	hasContinue: boolean?,
	continueLabel: string?,
	continueDetail: string?,
	onContinue: (() -> ())?,
	levels: { LevelEntry },
	onStartLevel: (LevelEntry) -> (),
	extraActions: { MainMenuAction }?,
	onExit: (() -> ())?,
	controlsHint: string?,
	viewportW: number?,
	viewportH: number?,
}

local function MainMenuScreen(props: MainMenuProps)
	local theme = ui.useTheme()
	local vw = props.viewportW or 640
	local vh = props.viewportH or 400
	local selectedIdx, setSelectedIdx = React.useState(1)
	local confirm = Confirm.useConfirmFlow()

	local levels = props.levels
	local curIdx = math.clamp(selectedIdx, 1, math.max(1, #levels))
	local curLevel: LevelEntry? = levels[curIdx]

	local menuItems: { kit.MenuListItem } = {}
	if props.hasContinue and props.onContinue ~= nil then
		table.insert(menuItems, {
			id = "__continue",
			label = props.continueLabel or "CONTINUE SAVED RUN",
			variant = "primary",
			tag = "main_continue_btn",
		})
	end
	for i = 1, #levels do
		local lv = levels[i]
		table.insert(menuItems, {
			id = "lv:" .. lv.id,
			label = lv.title,
			badge = lv.badge,
			variant = if i == curIdx and not props.hasContinue then "primary" elseif i == curIdx then "primary" else "secondary",
			tag = "main_level_" .. lv.id,
		})
	end
	if props.extraActions ~= nil then
		for i = 1, #props.extraActions do
			local act = props.extraActions[i]
			table.insert(menuItems, {
				id = "act:" .. act.id,
				label = act.label,
				variant = act.variant or "secondary",
				disabled = act.disabled,
				tag = act.tag or ("main_act_" .. act.id),
			})
		end
	end
	if props.onExit ~= nil then
		table.insert(menuItems, {
			id = "__exit",
			label = "EXIT GAME",
			variant = "danger",
			tag = "main_exit_btn",
		})
	end

	local function handleSelect(id: string)
		if id == "__continue" then
			if props.onContinue ~= nil then
				props.onContinue()
			end
			return
		end
		if id == "__exit" then
			local onExit = props.onExit
			if onExit ~= nil then
				confirm.ask({
					title = "CONFIRM EXIT",
					message = "EXIT TO DESKTOP?",
					detail = "UNSAVED PROGRESS WILL BE LOST.",
					confirmLabel = "OK",
					cancelLabel = "CANCEL",
					tone = "danger",
					onConfirm = onExit,
				})
			end
			return
		end
		if string.sub(id, 1, 3) == "lv:" then
			local lvId = string.sub(id, 4)
			for i = 1, #levels do
				if levels[i].id == lvId then
					if curIdx == i then
						props.onStartLevel(levels[i])
					else
						setSelectedIdx(i)
					end
					return
				end
			end
		end
		if string.sub(id, 1, 4) == "act:" and props.extraActions ~= nil then
			local actId = string.sub(id, 5)
			for i = 1, #props.extraActions do
				local act = props.extraActions[i]
				if act.id == actId then
					if act.confirm ~= nil then
						confirm.ask(act.confirm)
					else
						act.onClick()
					end
					return
				end
			end
		end
	end

	local bestRows: { any } = {}
	for i = 1, #levels do
		local lv = levels[i]
		table.insert(bestRows, React.createElement(kit.KeyValueRow, {
			key = "bt_" .. lv.id,
			label = lv.title,
			value = lv.bestTimeText or "--:--",
			valueTone = if lv.bestTimeText ~= nil and lv.bestTimeText ~= "--:--" then "success" else "muted",
		}))
	end

	return ui.Panel {
		tag = props.tag or "main_menu_screen",
		x = 0,
		y = 0,
		w = vw,
		h = vh,
		mode = "flex",
		dir = "column",
		justify = "space_between",
		align = "stretch",
		pad = 16,
		gap = 10,
		bg = ui.rgba(0.05, 0.07, 0.11, 0.94),
		border = theme.colors.transparent,

		-- Header
		ui.Row {
			h = 44,
			align = "center",
			justify = "space_between",
			bg = theme.colors.transparent,
			border = theme.colors.transparent,
			ui.Column {
				grow = 1,
				hMode = "fit",
				gap = 3,
				bg = theme.colors.transparent,
				border = theme.colors.transparent,
				ui.Label {
					tag = "main_menu_title",
					text = props.title,
					scale = 2.0,
					fg = theme.colors.accent,
				},
				if props.subtitle ~= nil
					then ui.Label {
						text = props.subtitle,
						scale = theme.fontScale.sm,
						fg = theme.colors.textMuted,
					}
					else nil,
			},
			if props.version ~= nil
				then React.createElement(kit.Badge, {
					tag = "main_menu_version",
					text = props.version,
					tone = "primary",
				}) :: any
				else nil,
		},

		React.createElement(kit.Divider, {}) :: any,

		-- Two-column content
		ui.Row {
			h = vh - 128,
			gap = 14,
			align = "stretch",
			bg = theme.colors.transparent,
			border = theme.colors.transparent,

			-- Left menu list
			React.createElement(kit.Card, {
				tag = "main_menu_nav_card",
				title = "MAIN MENU",
				w = 264,
				h = vh - 128,
				gap = 6,
				pad = 10,
			}, React.createElement(kit.MenuList, {
				tag = "main_menu_list",
				items = menuItems,
				selectedId = if curLevel ~= nil then ("lv:" .. curLevel.id) else nil,
				itemHeight = 26,
				gap = 5,
				onSelect = handleSelect,
			})) :: any,

			-- Right detail + best times
			ui.Column {
				grow = 1,
				h = vh - 128,
				gap = 10,
				align = "stretch",
				bg = theme.colors.transparent,
				border = theme.colors.transparent,

				React.createElement(kit.Card, {
					tag = "main_menu_preview_card",
					title = if curLevel ~= nil then curLevel.title else "SELECT LEVEL",
					gap = 6,
					pad = 10,
				}, {
					sub = if curLevel ~= nil and curLevel.subtitle ~= nil
						then ui.Label {
							text = curLevel.subtitle,
							scale = theme.fontScale.sm,
							fg = theme.colors.text,
						}
						else nil,
					cont = if props.hasContinue and props.continueDetail ~= nil
						then ui.Label {
							text = "SAVE: " .. props.continueDetail,
							scale = theme.fontScale.sm,
							fg = theme.colors.success,
						}
						else nil,
					playBtn = if curLevel ~= nil
						then React.createElement(kit.Button, {
							tag = "main_play_selected_btn",
							label = "PLAY " .. curLevel.title,
							variant = "primary",
							h = 28,
							onClick = function()
								props.onStartLevel(curLevel :: LevelEntry)
							end,
						})
						else nil,
				}) :: any,

				React.createElement(kit.Card, {
					tag = "main_menu_records_card",
					title = "BEST TIMES (L5 SAGEBIN1)",
					gap = 4,
					pad = 10,
				}, bestRows) :: any,
			},
		},

		-- Footer controls hint
		ui.Row {
			h = 20,
			align = "center",
			justify = "space_between",
			bg = theme.colors.transparent,
			border = theme.colors.transparent,
			ui.Label {
				text = props.controlsHint or "MOUSE / ARROWS: SELECT | ENTER: CONFIRM | TAB: SYSTEM | ESC: PAUSE",
				scale = theme.fontScale.sm,
				fg = theme.colors.textMuted,
			},
		},

		React.createElement(Confirm.ConfirmOverlay, {
			request = confirm.pending,
			viewportW = vw,
			viewportH = vh,
			onConfirm = confirm.accept,
			onCancel = confirm.cancel,
		}) :: any,
	}
end

return {
	MainMenuScreen = MainMenuScreen,
}
