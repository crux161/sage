--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-shell: Reusable Pause Menu Modal with OK/Cancel confirmation submenu.

local ui = require("@pkg/@waka/react-ui")
local kit = require("@pkg/@waka/ui-kit")
local Confirm = require("./confirm")
local React = ui.React

export type PauseExtraAction = {
	id: string,
	label: string,
	variant: string?,
	tag: string?,
	confirm: Confirm.ConfirmRequest?,
	onClick: () -> (),
}

export type PauseMenuProps = {
	tag: string?,
	title: string?,
	subtitle: string?,
	viewportW: number?,
	viewportH: number?,
	onResume: () -> (),
	onOpenSystem: (() -> ())?,
	extraActions: { PauseExtraAction }?,
	onRestart: (() -> ())?,
	onMainMenu: (() -> ())?,
	onExit: (() -> ())?,
}

local function PauseMenuModal(props: PauseMenuProps)
	local theme = ui.useTheme()
	local vw = props.viewportW or 640
	local vh = props.viewportH or 400
	local confirm = Confirm.useConfirmFlow()

	local rows: { any } = {}
	if props.subtitle ~= nil and props.subtitle ~= "" then
		table.insert(rows, ui.Label {
			key = "__pause_sub",
			text = props.subtitle,
			scale = theme.fontScale.sm,
			fg = theme.colors.textMuted,
		})
	end

	table.insert(rows, React.createElement(kit.Button, {
		key = "__resume",
		tag = "pause_resume_btn",
		label = "RESUME GAME",
		variant = "primary",
		h = 28,
		onClick = props.onResume,
	}))

	if props.onOpenSystem ~= nil then
		table.insert(rows, React.createElement(kit.Button, {
			key = "__system",
			tag = "pause_system_btn",
			label = "SYSTEM MENU [TAB]",
			variant = "secondary",
			h = 26,
			onClick = props.onOpenSystem,
		}))
	end

	if props.extraActions ~= nil then
		for i = 1, #props.extraActions do
			local act = props.extraActions[i]
			table.insert(rows, React.createElement(kit.Button, {
				key = "ex_" .. act.id,
				tag = act.tag or ("pause_extra_" .. act.id),
				label = act.label,
				variant = act.variant or "secondary",
				h = 26,
				onClick = function()
					if act.confirm ~= nil then
						confirm.ask(act.confirm)
					else
						act.onClick()
					end
				end,
			}))
		end
	end

	if props.onRestart ~= nil then
		local onRestart = props.onRestart
		table.insert(rows, React.createElement(kit.Button, {
			key = "__restart",
			tag = "pause_restart_btn",
			label = "RESTART LEVEL",
			variant = "secondary",
			h = 26,
			onClick = function()
				confirm.ask({
					title = "CONFIRM RESTART",
					message = "RESTART CURRENT LEVEL?",
					detail = "UNSAVED CHECKPOINT STATE WILL RESET.",
					confirmLabel = "OK",
					cancelLabel = "CANCEL",
					tone = "danger",
					onConfirm = onRestart,
				})
			end,
		}))
	end

	if props.onMainMenu ~= nil then
		local onMainMenu = props.onMainMenu
		table.insert(rows, React.createElement(kit.Button, {
			key = "__main_menu",
			tag = "pause_main_menu_btn",
			label = "RETURN TO MAIN MENU",
			variant = "danger",
			h = 26,
			onClick = function()
				confirm.ask({
					title = "RETURN TO TITLE",
					message = "LEAVE LEVEL FOR MAIN MENU?",
					detail = "SAVE FIRST TO KEEP YOUR RUN.",
					confirmLabel = "OK",
					cancelLabel = "CANCEL",
					tone = "danger",
					onConfirm = onMainMenu,
				})
			end,
		}))
	end

	if props.onExit ~= nil then
		local onExit = props.onExit
		table.insert(rows, React.createElement(kit.Button, {
			key = "__exit",
			tag = "pause_exit_btn",
			label = "EXIT GAME",
			variant = "danger",
			h = 26,
			onClick = function()
				confirm.ask({
					title = "CONFIRM EXIT",
					message = "QUIT TO DESKTOP?",
					confirmLabel = "OK",
					cancelLabel = "CANCEL",
					tone = "danger",
					onConfirm = onExit,
				})
			end,
		}))
	end

	return ui.Panel {
		tag = "pause_modal_root",
		x = 0,
		y = 0,
		w = vw,
		h = vh,
		mode = "manual",
		absolute = true,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,
		React.createElement(kit.Modal, {
			tag = props.tag or "shell_pause_modal",
			title = props.title or "PAUSED",
			w = 300,
			viewportW = vw,
			viewportH = vh,
			closeTag = "pause_close_btn",
			onClose = props.onResume,
		}, ui.Column {
			hMode = "fit",
			align = "stretch",
			gap = 6,
			bg = theme.colors.transparent,
			border = theme.colors.transparent,
			rows,
		}) :: any,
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
	PauseMenuModal = PauseMenuModal,
}
