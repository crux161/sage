--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-kit: Overlays (Modal, Toast, ToastHost, Tooltip) with FocusTrap & tick-clock expiry.

local ui = require("@pkg/@waka/react-ui")
local React = ui.React
local Nav = require("@pkg/@waka/ui-nav")
local Controls = require("./controls")

export type ModalProps = {
	tag: string?,
	title: string,
	w: number?,
	h: number?,
	viewportW: number?,
	viewportH: number?,
	closeTag: string?,
	onClose: (() -> ())?,
	children: any,
}

local function Modal(props: ModalProps)
	local theme = ui.useTheme()
	local vw = props.viewportW or 640
	local vh = props.viewportH or 400
	local cardW = props.w or 360

	local bodyKids: { any } = {
		ui.Row {
			key = "__modal_hdr",
			h = 28,
			align = "center",
			justify = "space_between",
			bg = theme.colors.transparent,
			border = theme.colors.transparent,
			ui.Label {
				text = props.title,
				scale = theme.fontScale.md,
				fg = theme.colors.accent,
			},
			if props.onClose ~= nil
				then React.createElement(Controls.Button, {
					tag = props.closeTag or "modal_close_btn",
					label = "X",
					variant = "danger",
					w = 32,
					h = 24,
					onClick = props.onClose,
				})
				else nil,
		},
		React.createElement(Controls.Divider, { key = "__modal_div" }),
	}
	if props.children ~= nil then
		table.insert(bodyKids, props.children)
	end

	return React.createElement(
		Nav.FocusTrap,
		{ active = true },
		ui.Panel {
			tag = props.tag or "modal_backdrop",
			x = 0,
			y = 0,
			w = vw,
			h = vh,
			absolute = true,
			dir = "column",
			justify = "center",
			align = "center",
			bg = ui.rgba(0.02, 0.03, 0.05, 0.72),
			border = theme.colors.transparent,
			ui.Panel {
				tag = "modal_card",
				w = cardW,
				h = props.h,
				hMode = if props.h ~= nil then "fixed" else "fit",
				dir = "column",
				align = "stretch",
				gap = theme.space.sm,
				pad = theme.space.md,
				bg = theme.colors.surface,
				border = theme.colors.accent,
				bodyKids,
			},
		}
	)
end

export type ToastItem = {
	id: string,
	text: string,
	tone: string?, -- "info" | "success" | "warning" | "danger"
	expiresAt: number?, -- tick-clock seconds (os.clock())
}

local function Toast(props: { tag: string?, text: string, tone: string? })
	local theme = ui.useTheme()
	local tone = props.tone or "info"
	local bdr = theme.colors.primaryHover
	if tone == "success" then
		bdr = theme.colors.success
	elseif tone == "warning" then
		bdr = theme.colors.warning
	elseif tone == "danger" then
		bdr = theme.colors.danger
	end

	return ui.Panel {
		tag = props.tag,
		hMode = "fit",
		dir = "row",
		align = "center",
		padX = theme.space.md,
		padY = theme.space.sm,
		bg = theme.colors.surface,
		border = bdr,
		ui.Label {
			text = props.text,
			scale = theme.fontScale.sm,
			fg = theme.colors.text,
		},
	}
end

export type ToastHostProps = {
	tag: string?,
	toasts: { ToastItem },
	nowSec: number?,
	x: number?,
	y: number?,
	w: number?,
}

local function ToastHost(props: ToastHostProps)
	local theme = ui.useTheme()
	local now = if props.nowSec ~= nil then props.nowSec else os.clock()
	local visibleEls: { any } = {}
	for i = 1, #props.toasts do
		local t = props.toasts[i]
		if t.expiresAt == nil or now < t.expiresAt then
			table.insert(visibleEls, React.createElement(Toast, {
				key = t.id,
				tag = "toast:" .. t.id,
				text = t.text,
				tone = t.tone,
			}))
		end
	end

	if #visibleEls == 0 then
		return nil
	end

	return ui.Panel {
		tag = props.tag or "toast_host",
		x = props.x or 380,
		y = props.y or 16,
		w = props.w or 244,
		hMode = "fit",
		absolute = true,
		dir = "column",
		align = "stretch",
		gap = theme.space.xs,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,
		visibleEls,
	}
end

export type TooltipProps = {
	tag: string?,
	text: string,
	visible: boolean,
	x: number,
	y: number,
}

local function Tooltip(props: TooltipProps)
	if not props.visible then
		return nil
	end
	local theme = ui.useTheme()
	return ui.Panel {
		tag = props.tag or "tooltip",
		x = props.x,
		y = props.y,
		wMode = "fit",
		hMode = "fit",
		absolute = true,
		dir = "row",
		padX = 8,
		padY = 4,
		bg = theme.colors.bg,
		border = theme.colors.accent,
		ui.Label {
			text = props.text,
			scale = theme.fontScale.sm,
			fg = theme.colors.text,
		},
	}
end

export type ConfirmDialogProps = {
	tag: string?,
	title: string,
	message: string,
	detail: string?,
	confirmLabel: string?,
	cancelLabel: string?,
	tone: string?, -- "primary" | "danger" | "secondary"
	w: number?,
	viewportW: number?,
	viewportH: number?,
	confirmTag: string?,
	cancelTag: string?,
	onConfirm: () -> (),
	onCancel: () -> (),
}

local function ConfirmDialog(props: ConfirmDialogProps)
	local theme = ui.useTheme()
	local confirmVariant = props.tone or "primary"
	local body: { any } = {
		ui.Label {
			key = "__confirm_msg",
			text = props.message,
			scale = theme.fontScale.sm,
			fg = theme.colors.text,
		},
	}
	if props.detail ~= nil and props.detail ~= "" then
		table.insert(body, ui.Label {
			key = "__confirm_detail",
			text = props.detail,
			scale = theme.fontScale.sm,
			fg = theme.colors.textMuted,
		})
	end
	table.insert(body, ui.Row {
		key = "__confirm_actions",
		h = 28,
		gap = theme.space.sm,
		align = "center",
		bg = theme.colors.transparent,
		border = theme.colors.transparent,
		React.createElement(Controls.Button, {
			tag = props.confirmTag or "confirm_ok_btn",
			label = props.confirmLabel or "OK",
			variant = confirmVariant,
			grow = 1,
			h = 26,
			onClick = props.onConfirm,
		}) :: any,
		React.createElement(Controls.Button, {
			tag = props.cancelTag or "confirm_cancel_btn",
			label = props.cancelLabel or "CANCEL",
			variant = "secondary",
			grow = 1,
			h = 26,
			onClick = props.onCancel,
		}) :: any,
	})

	return React.createElement(Modal, {
		tag = props.tag or "confirm_dialog",
		title = props.title,
		w = props.w or 320,
		viewportW = props.viewportW,
		viewportH = props.viewportH,
		closeTag = "confirm_close_btn",
		onClose = props.onCancel,
	}, ui.Column {
		hMode = "fit",
		align = "stretch",
		gap = theme.space.sm,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,
		body,
	})
end

return {
	Modal = Modal,
	ConfirmDialog = ConfirmDialog,
	Toast = Toast,
	ToastHost = ToastHost,
	Tooltip = Tooltip,
}
