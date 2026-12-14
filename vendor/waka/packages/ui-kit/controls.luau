--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-kit: Core themed controls (Button, Toggle, Slider, ProgressBar, Card, Badge, Divider).

local ui = require("@pkg/@waka/react-ui")
local React = ui.React

export type ButtonProps = {
	tag: string?,
	label: string,
	variant: string?, -- "primary" | "secondary" | "danger" | "ghost"
	disabled: boolean?,
	w: number?,
	h: number?,
	grow: number?,
	onClick: (() -> ())?,
}

local function Button(props: ButtonProps)
	local theme = ui.useTheme()
	local variant = props.variant or "primary"
	local disabled = props.disabled == true

	local bg = theme.colors.primary
	local hoverBg = theme.colors.primaryHover
	if disabled then
		bg = ui.withAlpha(theme.colors.track, 0.55)
		hoverBg = bg
	elseif variant == "secondary" then
		bg = theme.colors.surface
		hoverBg = theme.colors.surfaceHover
	elseif variant == "danger" then
		bg = theme.colors.danger
		hoverBg = ui.rgba(0.96, 0.36, 0.36, 1.0)
	elseif variant == "ghost" then
		bg = theme.colors.transparent
		hoverBg = theme.colors.surfaceHover
	end

	return ui.Button {
		tag = props.tag,
		text = props.label,
		w = props.w,
		h = props.h or 28,
		grow = props.grow,
		bg = bg,
		hoverBg = hoverBg,
		focusable = not disabled,
		onClick = if disabled then nil else function(_wid: number)
			if props.onClick ~= nil then
				props.onClick()
			end
		end,
	}
end

export type ToggleProps = {
	tag: string?,
	label: string,
	checked: boolean,
	disabled: boolean?,
	w: number?,
	h: number?,
	onChange: ((boolean) -> ())?,
}

local function Toggle(props: ToggleProps)
	local theme = ui.useTheme()
	local disabled = props.disabled == true
	return ui.Toggle {
		tag = props.tag,
		text = props.label,
		checked = props.checked,
		w = props.w,
		h = props.h or 24,
		bg = theme.colors.track,
		activeBg = if disabled then theme.colors.textMuted else theme.colors.success,
		focusable = not disabled,
		onChange = if disabled then nil else function(nextVal: boolean, _wid: number)
			if props.onChange ~= nil then
				props.onChange(nextVal)
			end
		end,
	}
end

export type SliderProps = {
	tag: string?,
	label: string?,
	min: number?,
	max: number?,
	value: number,
	w: number?,
	h: number?,
	grow: number?,
	showValue: boolean?,
	formatValue: ((number) -> string)?,
	onChange: ((number) -> ())?,
}

local function Slider(props: SliderProps)
	local theme = ui.useTheme()
	local minV = if props.min ~= nil then props.min else 0
	local maxV = if props.max ~= nil then props.max else 1
	local fmt = props.formatValue or function(v: number): string
		return tostring(math.floor(v * 100 + 0.5)) .. "%"
	end

	local labelText = props.label or ""
	if props.showValue ~= false then
		if labelText ~= "" then
			labelText = labelText .. " " .. fmt(props.value)
		else
			labelText = fmt(props.value)
		end
	end

	return ui.Slider {
		tag = props.tag,
		text = labelText,
		min = minV,
		max = maxV,
		value = props.value,
		w = props.w,
		h = props.h or 24,
		grow = props.grow,
		track = theme.colors.track,
		fill = theme.colors.primaryHover,
		onChange = function(nextVal: number, _wid: number)
			if props.onChange ~= nil then
				props.onChange(nextVal)
			end
		end,
	}
end

export type ProgressBarProps = {
	tag: string?,
	label: string?,
	value: number,
	max: number?,
	tone: string?, -- "auto" | "primary" | "success" | "warning" | "danger"
	h: number?,
}

local function ProgressBar(props: ProgressBarProps)
	local theme = ui.useTheme()
	local maxV = if props.max ~= nil and props.max > 0 then props.max else 1
	local frac = math.clamp(props.value / maxV, 0, 1)
	local tone = props.tone or "auto"

	local fill = theme.colors.primary
	if tone == "auto" then
		fill = if frac > 0.5 then theme.colors.success elseif frac > 0.25 then theme.colors.warning else theme.colors.danger
	elseif tone == "success" then
		fill = theme.colors.success
	elseif tone == "warning" then
		fill = theme.colors.warning
	elseif tone == "danger" then
		fill = theme.colors.danger
	end

	if props.label == nil or props.label == "" then
		return ui.ProgressBar {
			tag = props.tag,
			h = props.h or 16,
			value = frac,
			bg = theme.colors.track,
			fill = fill,
		}
	end

	return ui.Column {
		hMode = "fit",
		align = "stretch",
		gap = 2,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,
		ui.Label {
			text = props.label,
			scale = theme.fontScale.sm,
			fg = theme.colors.textMuted,
		},
		ui.ProgressBar {
			tag = props.tag,
			h = props.h or 16,
			value = frac,
			bg = theme.colors.track,
			fill = fill,
		},
	}
end

export type BadgeProps = {
	tag: string?,
	text: string,
	tone: string?, -- "accent" | "primary" | "success" | "warning" | "danger" | "muted"
}

local function Badge(props: BadgeProps)
	local theme = ui.useTheme()
	local tone = props.tone or "accent"
	local fg = theme.colors.accent
	if tone == "primary" then
		fg = theme.colors.primaryHover
	elseif tone == "success" then
		fg = theme.colors.success
	elseif tone == "warning" then
		fg = theme.colors.warning
	elseif tone == "danger" then
		fg = theme.colors.danger
	elseif tone == "muted" then
		fg = theme.colors.textMuted
	end

	return ui.Panel {
		tag = props.tag,
		wMode = "fit",
		hMode = "fit",
		mode = "flex",
		dir = "row",
		align = "center",
		padX = 6,
		padY = 2,
		bg = theme.colors.bg,
		border = fg,
		ui.Label {
			text = props.text,
			scale = theme.fontScale.sm,
			fg = fg,
		},
	}
end

export type CardProps = {
	tag: string?,
	title: string?,
	x: number?,
	y: number?,
	w: number?,
	h: number?,
	hMode: string?,
	gap: number?,
	pad: number?,
	children: any,
}

local function Card(props: CardProps)
	local theme = ui.useTheme()
	local kids: { any } = {}
	if props.title ~= nil and props.title ~= "" then
		table.insert(kids, ui.Label {
			key = "__card_title",
			text = props.title,
			scale = theme.fontScale.md,
			fg = theme.colors.accent,
		})
	end
	if props.children ~= nil then
		table.insert(kids, props.children)
	end

	return ui.Panel {
		tag = props.tag,
		x = props.x,
		y = props.y,
		w = props.w,
		h = props.h,
		hMode = props.hMode or (if props.h ~= nil then "fixed" else "fit"),
		dir = "column",
		align = "stretch",
		gap = if props.gap ~= nil then props.gap else theme.space.sm,
		pad = if props.pad ~= nil then props.pad else theme.space.md,
		bg = theme.colors.surface,
		border = theme.colors.border,
		kids,
	}
end

local function Divider(props: { tag: string? }?)
	local theme = ui.useTheme()
	local tag = if props ~= nil then props.tag else nil
	return ui.Panel {
		tag = tag,
		h = 2,
		bg = theme.colors.border,
		border = theme.colors.transparent,
	}
end

export type KeyValueRowProps = {
	tag: string?,
	label: string,
	value: string,
	valueTone: string?, -- "text" | "accent" | "success" | "warning" | "danger" | "muted"
	h: number?,
}

local function KeyValueRow(props: KeyValueRowProps)
	local theme = ui.useTheme()
	local tone = props.valueTone or "text"
	local fg = theme.colors.text
	if tone == "accent" then
		fg = theme.colors.accent
	elseif tone == "success" then
		fg = theme.colors.success
	elseif tone == "warning" then
		fg = theme.colors.warning
	elseif tone == "danger" then
		fg = theme.colors.danger
	elseif tone == "muted" then
		fg = theme.colors.textMuted
	end

	return ui.Row {
		tag = props.tag,
		h = props.h or 18,
		align = "center",
		justify = "space_between",
		bg = theme.colors.transparent,
		border = theme.colors.transparent,
		ui.Label {
			text = props.label,
			scale = theme.fontScale.sm,
			fg = theme.colors.textMuted,
		},
		ui.Label {
			text = props.value,
			scale = theme.fontScale.sm,
			fg = fg,
		},
	}
end

export type MenuListItem = {
	id: string,
	label: string,
	badge: string?,
	variant: string?,
	disabled: boolean?,
	tag: string?,
}

export type MenuListProps = {
	tag: string?,
	items: { MenuListItem },
	selectedId: string?,
	itemHeight: number?,
	gap: number?,
	onSelect: ((string) -> ())?,
}

local function MenuList(props: MenuListProps)
	local theme = ui.useTheme()
	local itemH = props.itemHeight or 26
	local gap = if props.gap ~= nil then props.gap else theme.space.xs
	local rows: { any } = {}
	for i = 1, #props.items do
		local it = props.items[i]
		local isSelected = props.selectedId ~= nil and props.selectedId == it.id
		local variant = if it.variant ~= nil
			then it.variant
			elseif isSelected then "primary"
			else "secondary"
		local text = it.label
		if it.badge ~= nil and it.badge ~= "" then
			text = text .. " [" .. it.badge .. "]"
		end
		table.insert(rows, React.createElement(Button, {
			key = it.id,
			tag = it.tag or ("menu_item:" .. it.id),
			label = (if isSelected then "> " else "") .. text,
			variant = variant,
			disabled = it.disabled,
			h = itemH,
			onClick = function()
				if props.onSelect ~= nil then
					props.onSelect(it.id)
				end
			end,
		}))
	end

	return ui.Column {
		tag = props.tag or "menu_list",
		hMode = "fit",
		align = "stretch",
		gap = gap,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,
		rows,
	}
end

return {
	Button = Button,
	Toggle = Toggle,
	Slider = Slider,
	ProgressBar = ProgressBar,
	Badge = Badge,
	Card = Card,
	Divider = Divider,
	KeyValueRow = KeyValueRow,
	MenuList = MenuList,
}
