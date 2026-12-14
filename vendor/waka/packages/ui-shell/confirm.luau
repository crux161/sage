--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-shell: Reusable OK/Cancel confirmation submenu hook & overlay.

local ui = require("@pkg/@waka/react-ui")
local kit = require("@pkg/@waka/ui-kit")
local React = ui.React

export type ConfirmRequest = {
	title: string,
	message: string,
	detail: string?,
	confirmLabel: string?,
	cancelLabel: string?,
	tone: string?, -- "primary" | "danger" | "secondary"
	onConfirm: () -> (),
	onCancel: (() -> ())?,
}

export type ConfirmFlow = {
	pending: ConfirmRequest?,
	ask: (ConfirmRequest) -> (),
	cancel: () -> (),
	accept: () -> (),
}

local function useConfirmFlow(): ConfirmFlow
	local pendingRaw, setPending = React.useState(nil :: any)
	local pending: ConfirmRequest? = pendingRaw

	local ask = React.useCallback(function(req: ConfirmRequest)
		setPending(req)
	end, {})

	local cancel = React.useCallback(function()
		local cur = pending
		setPending(nil)
		if cur ~= nil and cur.onCancel ~= nil then
			cur.onCancel()
		end
	end, { pending })

	local accept = React.useCallback(function()
		local cur = pending
		setPending(nil)
		if cur ~= nil then
			cur.onConfirm()
		end
	end, { pending })

	return {
		pending = pending,
		ask = ask,
		cancel = cancel,
		accept = accept,
	}
end

export type ConfirmOverlayProps = {
	request: ConfirmRequest?,
	viewportW: number?,
	viewportH: number?,
	onConfirm: () -> (),
	onCancel: () -> (),
}

local function ConfirmOverlay(props: ConfirmOverlayProps): any
	local req = props.request
	if req == nil then
		return nil
	end
	return React.createElement(kit.ConfirmDialog, {
		tag = "shell_confirm_dialog",
		title = req.title,
		message = req.message,
		detail = req.detail,
		confirmLabel = req.confirmLabel or "OK",
		cancelLabel = req.cancelLabel or "CANCEL",
		tone = req.tone or "primary",
		viewportW = props.viewportW,
		viewportH = props.viewportH,
		confirmTag = "shell_confirm_ok",
		cancelTag = "shell_confirm_cancel",
		onConfirm = props.onConfirm,
		onCancel = props.onCancel,
	})
end

return {
	useConfirmFlow = useConfirmFlow,
	ConfirmOverlay = ConfirmOverlay,
}
