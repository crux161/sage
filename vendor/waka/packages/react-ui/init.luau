--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/react-ui: Declarative In-Game UI over SAGE Ω17 (DR-W-0015 / DR-W-0019).

local React = require("@pkg/@jsdotlua/react")
local Theme = require("./theme")
local Hooks = require("./hooks")
local Reconciler = require("./reconciler")
local Builder = require("./builder")

export type ColorRGBA = Theme.ColorRGBA
export type Theme = Theme.Theme
export type UiHost = Reconciler.UiHost
export type UiRoot = Reconciler.UiRoot
export type PanelProps = Builder.PanelProps
export type LabelProps = Builder.LabelProps
export type ProgressBarProps = Builder.ProgressBarProps
export type ButtonProps = Builder.ButtonProps
export type ToggleProps = Builder.ToggleProps
export type SliderProps = Builder.SliderProps
export type SpacerProps = Builder.SpacerProps

return {
	React = React,
	createRoot = Reconciler.createRoot,

	-- Luau Builder DSL (zero JSX / zero compiler patches)
	Panel = Builder.Panel,
	Row = Builder.Row,
	Column = Builder.Column,
	Label = Builder.Label,
	ProgressBar = Builder.ProgressBar,
	Button = Builder.Button,
	Toggle = Builder.Toggle,
	Slider = Builder.Slider,
	Spacer = Builder.Spacer,

	-- Structured concurrency & UI hooks
	useTask = Hooks.useTask,
	useWakaTask = Hooks.useWakaTask,
	EventKind = Hooks.EventKind,

	-- Typed theme tokens
	rgba = Theme.rgba,
	withAlpha = Theme.withAlpha,
	defaultTheme = Theme.defaultTheme,
	createTheme = Theme.createTheme,
	ThemeContext = Theme.ThemeContext,
	ThemeProvider = Theme.ThemeProvider,
	useTheme = Theme.useTheme,
}
