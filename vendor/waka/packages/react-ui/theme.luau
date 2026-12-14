--!strict
-- SPDX-License-Identifier: Apache-2.0
-- Waka U1 Typed Theme Tokens & ThemeContext (DR-W-0019).

local React = require("@pkg/@jsdotlua/react")

export type ColorRGBA = { number }

export type ColorTokens = {
	bg: ColorRGBA,
	surface: ColorRGBA,
	surfaceHover: ColorRGBA,
	border: ColorRGBA,
	text: ColorRGBA,
	textMuted: ColorRGBA,
	primary: ColorRGBA,
	primaryHover: ColorRGBA,
	accent: ColorRGBA,
	success: ColorRGBA,
	warning: ColorRGBA,
	danger: ColorRGBA,
	focusRing: ColorRGBA,
	track: ColorRGBA,
	transparent: ColorRGBA,
}

export type SpacingTokens = {
	xs: number,
	sm: number,
	md: number,
	lg: number,
	xl: number,
}

export type FontScaleTokens = {
	sm: number,
	md: number,
	lg: number,
	title: number,
}

export type Theme = {
	colors: ColorTokens,
	space: SpacingTokens,
	fontScale: FontScaleTokens,
}

local function rgba(r: number, g: number, b: number, a: number?): ColorRGBA
	return { r, g, b, if a ~= nil then a else 1.0 }
end

local function withAlpha(c: ColorRGBA, a: number): ColorRGBA
	return { c[1] or 0, c[2] or 0, c[3] or 0, a }
end

local defaultTheme: Theme = {
	colors = {
		bg = rgba(0.05, 0.07, 0.10, 0.92),
		surface = rgba(0.09, 0.12, 0.17, 0.92),
		surfaceHover = rgba(0.15, 0.21, 0.30, 0.96),
		border = rgba(0.32, 0.42, 0.56, 0.85),
		text = rgba(0.96, 0.97, 1.00, 1.00),
		textMuted = rgba(0.68, 0.74, 0.82, 0.95),
		primary = rgba(0.18, 0.42, 0.72, 0.96),
		primaryHover = rgba(0.26, 0.54, 0.86, 1.00),
		accent = rgba(0.96, 0.78, 0.26, 1.00),
		success = rgba(0.24, 0.80, 0.46, 1.00),
		warning = rgba(0.94, 0.64, 0.18, 1.00),
		danger = rgba(0.88, 0.28, 0.28, 1.00),
		focusRing = rgba(1.00, 0.84, 0.24, 0.98),
		track = rgba(0.12, 0.15, 0.20, 0.92),
		transparent = rgba(0.00, 0.00, 0.00, 0.00),
	},
	space = {
		xs = 4,
		sm = 8,
		md = 12,
		lg = 16,
		xl = 24,
	},
	fontScale = {
		sm = 0.80,
		md = 1.00,
		lg = 1.25,
		title = 1.50,
	},
}

local function mergeTable(base: { [string]: any }, patch: { [string]: any }?): { [string]: any }
	local out: { [string]: any } = {}
	for k, v in pairs(base) do
		out[k] = v
	end
	if patch then
		for k, v in pairs(patch) do
			out[k] = v
		end
	end
	return out
end

local function createTheme(overrides: {
	colors: { [string]: ColorRGBA }?,
	space: { [string]: number }?,
	fontScale: { [string]: number }?,
}?): Theme
	if not overrides then
		return defaultTheme
	end
	return {
		colors = mergeTable(defaultTheme.colors :: any, overrides.colors :: any) :: ColorTokens,
		space = mergeTable(defaultTheme.space :: any, overrides.space :: any) :: SpacingTokens,
		fontScale = mergeTable(defaultTheme.fontScale :: any, overrides.fontScale :: any) :: FontScaleTokens,
	}
end

local ThemeContext = React.createContext(defaultTheme)

local function ThemeProvider(props: { theme: Theme?, children: any })
	local value = if props.theme ~= nil then props.theme else defaultTheme
	return React.createElement(ThemeContext.Provider, { value = value }, props.children)
end

local function useTheme(): Theme
	return React.useContext(ThemeContext)
end

return {
	rgba = rgba,
	withAlpha = withAlpha,
	defaultTheme = defaultTheme,
	createTheme = createTheme,
	ThemeContext = ThemeContext,
	ThemeProvider = ThemeProvider,
	useTheme = useTheme,
}
