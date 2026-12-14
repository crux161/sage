--!strict
-- SPDX-License-Identifier: Apache-2.0
-- Waka U1 Zero-Compiler-Patch Luau Builder DSL (DR-W-0019).
-- Idiomatic Luau table-call syntax without JSX or Luau parser patches:
--
--   ui.Panel {
--       dir = "column", gap = 8, pad = 12, bg = theme.colors.surface,
--       ui.Label { text = "MISSION HUD" },
--       ui.Button { text = "PLAY", onClick = onPlay },
--   }

local React = require("@pkg/@jsdotlua/react")
local ThemeMod = require("./theme")

export type ColorRGBA = ThemeMod.ColorRGBA

export type LayoutProps = {
	key: string?,
	tag: string?,
	visible: boolean?,
	focusable: boolean?,
	x: number?,
	y: number?,
	w: number?,
	h: number?,
	mode: string?, -- "manual" | "flex"
	dir: string?, -- "row" | "column"
	justify: string?, -- "start" | "center" | "end" | "space_between" | "space_around"
	align: string?, -- "start" | "center" | "end" | "stretch"
	gap: number?,
	wMode: string?, -- "fixed" | "fit" | "grow" | "percent"
	hMode: string?, -- "fixed" | "fit" | "grow" | "percent"
	grow: number?,
	shrink: number?,
	minW: number?,
	maxW: number?,
	minH: number?,
	maxH: number?,
	absolute: boolean?,
	pad: number?,
	padX: number?,
	padY: number?,
	padLeft: number?,
	padTop: number?,
	padRight: number?,
	padBottom: number?,
	clip: boolean?,
	scrollX: number?,
	scrollY: number?,
	onHoverEnter: ((number) -> ())?,
	onHoverExit: ((number) -> ())?,
	onFocus: ((number) -> ())?,
	onBlur: ((number) -> ())?,
	onScroll: ((number, number) -> ())?,
}

export type PanelProps = LayoutProps & {
	bg: ColorRGBA?,
	border: ColorRGBA?,
	[number]: any,
}

export type LabelProps = LayoutProps & {
	text: string,
	scale: number?,
	fg: ColorRGBA?,
}

export type ProgressBarProps = LayoutProps & {
	value: number,
	bg: ColorRGBA?,
	fill: ColorRGBA?,
}

export type ButtonProps = LayoutProps & {
	text: string,
	bg: ColorRGBA?,
	hoverBg: ColorRGBA?,
	onClick: ((number) -> ())?,
}

export type ToggleProps = LayoutProps & {
	text: string,
	checked: boolean,
	bg: ColorRGBA?,
	activeBg: ColorRGBA?,
	onChange: ((boolean, number) -> ())?,
	onToggle: ((boolean, number) -> ())?,
}

export type SliderProps = LayoutProps & {
	text: string?,
	min: number?,
	max: number?,
	value: number,
	track: ColorRGBA?,
	fill: ColorRGBA?,
	onChange: ((number, number) -> ())?,
	onSlide: ((number, number) -> ())?,
}

export type SpacerProps = {
	key: string?,
	grow: number?,
	w: number?,
	h: number?,
}

local function appendChildren(dst: { any }, src: any)
	if src == nil or src == false then
		return
	end
	if type(src) == "table" and src["$$typeof"] == nil then
		-- Array entries first in strict index order (preserving each element's `key` prop!)
		local maxN = 0
		local strKeys: { string } = {}
		for k in pairs(src) do
			if type(k) == "number" then
				if k > maxN then
					maxN = k
				end
			elseif type(k) == "string" then
				table.insert(strKeys, k)
			end
		end
		for i = 1, maxN do
			local v = src[i]
			if v ~= nil and v ~= false then
				table.insert(dst, v)
			end
		end
		if #strKeys > 0 then
			table.sort(strKeys)
			for i = 1, #strKeys do
				local v = src[strKeys[i]]
				if v ~= nil and v ~= false then
					table.insert(dst, v)
				end
			end
		end
	else
		table.insert(dst, src)
	end
end

-- Splits a Builder DSL table into named React props and a deterministic ordered
-- child array (preserving each child's explicit `key` prop for keyed reconciliation).
local function splitSpec(spec: { [any]: any }): ({ [string]: any }, any)
	local props: { [string]: any } = {}
	local arrayChildren: { any } = {}
	local childCount = 0

	for k, v in pairs(spec) do
		if type(k) == "number" then
			if v ~= nil and v ~= false then
				arrayChildren[k] = v
				if k > childCount then
					childCount = k
				end
			end
		elseif k ~= "children" then
			props[k :: string] = v
		end
	end

	if childCount == 0 and spec.children == nil then
		return props, nil
	end

	local ordered: { any } = {}
	for i = 1, childCount do
		appendChildren(ordered, arrayChildren[i])
	end
	if spec.children ~= nil then
		appendChildren(ordered, spec.children)
	end

	if #ordered == 0 then
		return props, nil
	end
	return props, ordered
end

local function makeHost(kind: string, spec: { [any]: any }): any
	local props, children = splitSpec(spec)
	if children ~= nil then
		return React.createElement(kind, props, children)
	end
	return React.createElement(kind, props)
end

local function Panel(spec: PanelProps): any
	return makeHost("Panel", spec :: any)
end

local function Row(spec: PanelProps): any
	local merged: { [any]: any } = { mode = "flex", dir = "row" }
	for k, v in pairs(spec :: any) do
		merged[k] = v
	end
	return makeHost("Panel", merged)
end

local function Column(spec: PanelProps): any
	local merged: { [any]: any } = { mode = "flex", dir = "column" }
	for k, v in pairs(spec :: any) do
		merged[k] = v
	end
	return makeHost("Panel", merged)
end

local function Label(spec: LabelProps): any
	return makeHost("Label", spec :: any)
end

local function ProgressBar(spec: ProgressBarProps): any
	return makeHost("ProgressBar", spec :: any)
end

local function Button(spec: ButtonProps): any
	return makeHost("Button", spec :: any)
end

local function Toggle(spec: ToggleProps): any
	return makeHost("Toggle", spec :: any)
end

local function Slider(spec: SliderProps): any
	return makeHost("Slider", spec :: any)
end

local function Spacer(spec: SpacerProps?): any
	local s: { [string]: any } = if spec ~= nil then (spec :: any) else {}
	local t = ThemeMod.defaultTheme.colors.transparent
	return React.createElement("Panel", {
		key = s.key,
		w = s.w or 0,
		h = s.h or 0,
		grow = if s.grow ~= nil then s.grow else 1,
		bg = t,
		border = t,
	})
end

return {
	Panel = Panel,
	Row = Row,
	Column = Column,
	Label = Label,
	ProgressBar = ProgressBar,
	Button = Button,
	Toggle = Toggle,
	Slider = Slider,
	Spacer = Spacer,
}
