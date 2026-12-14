--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-kit: First-party pure-Luau UI component library over waka/react-ui + Ω17 sage_ui.

local Controls = require("./controls")
local Scroll = require("./scroll_list")
local Overlays = require("./overlays")

export type ButtonProps = Controls.ButtonProps
export type ToggleProps = Controls.ToggleProps
export type SliderProps = Controls.SliderProps
export type ProgressBarProps = Controls.ProgressBarProps
export type BadgeProps = Controls.BadgeProps
export type CardProps = Controls.CardProps
export type KeyValueRowProps = Controls.KeyValueRowProps
export type MenuListItem = Controls.MenuListItem
export type MenuListProps = Controls.MenuListProps
export type ScrollListProps = Scroll.ScrollListProps
export type ModalProps = Overlays.ModalProps
export type ConfirmDialogProps = Overlays.ConfirmDialogProps
export type ToastItem = Overlays.ToastItem
export type ToastHostProps = Overlays.ToastHostProps
export type TooltipProps = Overlays.TooltipProps

return {
	Button = Controls.Button,
	Toggle = Controls.Toggle,
	Slider = Controls.Slider,
	ProgressBar = Controls.ProgressBar,
	Badge = Controls.Badge,
	Card = Controls.Card,
	Divider = Controls.Divider,
	KeyValueRow = Controls.KeyValueRow,
	MenuList = Controls.MenuList,
	ScrollList = Scroll.ScrollList,
	Modal = Overlays.Modal,
	ConfirmDialog = Overlays.ConfirmDialog,
	Toast = Overlays.Toast,
	ToastHost = Overlays.ToastHost,
	Tooltip = Overlays.Tooltip,
}
