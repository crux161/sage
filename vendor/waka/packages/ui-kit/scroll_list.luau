--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-kit: Clipped scrollable flex list (ScrollList) over Ω17 clip_children & scroll_y.

local ui = require("@pkg/@waka/react-ui")
local React = ui.React

export type ScrollListProps = {
	tag: string?,
	height: number,
	scrollY: number?,
	gap: number?,
	pad: number?,
	items: { any },
	keyExtractor: ((any, number) -> string)?,
	renderItem: (any, number) -> any,
	emptyText: string?,
	onScroll: ((number) -> ())?,
}

local function ScrollList(props: ScrollListProps)
	local theme = ui.useTheme()
	local internalScroll, setInternalScroll = React.useState(props.scrollY or 0)
	local effectiveScroll = if props.scrollY ~= nil then props.scrollY else internalScroll

	local rows: { any } = {}
	if #props.items == 0 then
		if props.emptyText ~= nil and props.emptyText ~= "" then
			table.insert(rows, ui.Label {
				key = "__empty",
				text = props.emptyText,
				scale = theme.fontScale.sm,
				fg = theme.colors.textMuted,
			})
		end
	else
		for i = 1, #props.items do
			local item = props.items[i]
			local k = if props.keyExtractor ~= nil then props.keyExtractor(item, i) else tostring(i)
			local el = props.renderItem(item, i)
			if el ~= nil then
				table.insert(rows, ui.Panel {
					key = k,
					hMode = "fit",
					shrink = 0,
					mode = "flex",
					dir = "column",
					align = "stretch",
					bg = theme.colors.transparent,
					border = theme.colors.transparent,
					el,
				})
			end
		end
	end

	return ui.Panel {
		tag = props.tag,
		h = props.height,
		dir = "column",
		align = "stretch",
		gap = if props.gap ~= nil then props.gap else theme.space.xs,
		pad = if props.pad ~= nil then props.pad else theme.space.sm,
		clip = true,
		scrollY = effectiveScroll,
		bg = theme.colors.bg,
		border = theme.colors.border,
		onScroll = function(nextY: number, _wid: number)
			setInternalScroll(nextY)
			if props.onScroll ~= nil then
				props.onScroll(nextY)
			end
		end,
		rows,
	}
end

return {
	ScrollList = ScrollList,
}
