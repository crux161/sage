--!strict
-- SPDX-License-Identifier: Apache-2.0
-- U1 Reference Example: Mission Demo HUD rebuilt declaratively with waka/react-ui,
-- Ω17 C99 flexbox, Luau Builder DSL (zero JSX/parser patches), typed theme tokens,
-- zero-re-entry queued events, and component-owned useTask structured concurrency.

local ui = require("@pkg/@waka/react-ui")
local React = ui.React

export type ObjectiveItem = {
	guid: string,
	label: string,
	done: boolean,
}

export type HudProps = {
	hp: number,
	maxHp: number,
	alert: string,
	objectives: { ObjectiveItem },
	muted: boolean?,
	drumsGain: number?,
	onReload: (() -> ())?,
	onToggleMute: ((boolean) -> ())?,
	onDrumsChange: ((number) -> ())?,
	onPulseTask: (() -> ())?,
	wakaTaskModule: string?,
	wakaTaskFn: string?,
	showTicker: boolean?,
}

local function ObjectiveRow(props: { guid: string, label: string, done: boolean })
	local theme = ui.useTheme()
	return ui.Label {
		tag = "obj:" .. props.guid,
		text = (if props.done then "[X] " else "[ ] ") .. props.label,
		scale = theme.fontScale.sm,
		fg = if props.done then theme.colors.success else theme.colors.text,
	}
end

local function AlertTicker(props: { alert: string, taskFn: (() -> ())?, wakaTaskModule: string?, wakaTaskFn: string? })
	local theme = ui.useTheme()
	ui.useTask(function()
		if props.taskFn ~= nil then
			props.taskFn()
		end
	end, { props.alert :: any, props.taskFn :: any })

	ui.useWakaTask(props.wakaTaskModule, props.wakaTaskFn, {
		props.alert :: any,
		props.wakaTaskModule :: any,
		props.wakaTaskFn :: any,
	})

	local badgeColor = if props.alert == "escape"
		then theme.colors.danger
		elseif props.alert == "caution" then theme.colors.warning
		else theme.colors.accent

	return ui.Label {
		tag = "alert_label",
		text = "ALERT: " .. string.upper(props.alert),
		scale = theme.fontScale.sm,
		fg = badgeColor,
	}
end

local function MissionHud(props: HudProps)
	local theme = ui.useTheme()
	local reloads, setReloads = React.useState(0)
	local muted, setMuted = React.useState(if props.muted ~= nil then props.muted else false)
	local drums, setDrums = React.useState(if props.drumsGain ~= nil then props.drumsGain else 0.5)

	local hpFrac = if props.maxHp > 0 then math.clamp(props.hp / props.maxHp, 0, 1) else 0
	local hpColor = if hpFrac > 0.5 then theme.colors.success elseif hpFrac > 0.25 then theme.colors.warning else theme.colors.danger

	local objectiveEls: { any } = {}
	for i = 1, #props.objectives do
		local obj = props.objectives[i]
		-- Keyed by stable SageGuid (DR-W-0015 derived state invariant)
		table.insert(objectiveEls, React.createElement(ObjectiveRow, {
			key = obj.guid,
			guid = obj.guid,
			label = obj.label,
			done = obj.done,
		}))
	end

	return ui.Panel {
		tag = "hud_root",
		x = 16,
		y = 16,
		w = 320,
		hMode = "fit",
		dir = "column",
		align = "stretch",
		gap = theme.space.sm,
		pad = theme.space.md,
		bg = theme.colors.surface,
		border = theme.colors.border,

		ui.Row {
			tag = "hud_header",
			h = 20,
			align = "center",
			justify = "space_between",
			bg = theme.colors.transparent,
			border = theme.colors.transparent,
			ui.Label {
				tag = "hud_title",
				text = "MISSION HUD",
				scale = theme.fontScale.md,
				fg = theme.colors.accent,
			},
			if props.showTicker ~= false
				then React.createElement(AlertTicker, {
					alert = props.alert,
					taskFn = props.onPulseTask,
					wakaTaskModule = props.wakaTaskModule,
					wakaTaskFn = props.wakaTaskFn,
				})
				else nil,
		},

		ui.ProgressBar {
			tag = "hp_bar",
			h = 18,
			value = hpFrac,
			bg = theme.colors.track,
			fill = hpColor,
		},

		ui.Column {
			tag = "objectives_list",
			hMode = "fit",
			align = "stretch",
			gap = theme.space.xs,
			pad = theme.space.sm,
			bg = theme.colors.bg,
			border = theme.colors.border,
			objectiveEls,
		},

		ui.Row {
			tag = "controls_row",
			h = 28,
			gap = theme.space.sm,
			align = "center",
			bg = theme.colors.transparent,
			border = theme.colors.transparent,
			ui.Button {
				tag = "reload_btn",
				grow = 1,
				h = 28,
				text = if reloads > 0 then ("RELOAD #" .. tostring(reloads)) else "RELOAD [F9]",
				bg = theme.colors.primary,
				hoverBg = theme.colors.primaryHover,
				onClick = function()
					setReloads(function(prev: number)
						return prev + 1
					end)
					if props.onReload ~= nil then
						props.onReload()
					end
				end,
			},
			ui.Toggle {
				tag = "mute_toggle",
				w = 104,
				h = 24,
				text = "MUTE",
				checked = muted,
				bg = theme.colors.track,
				activeBg = theme.colors.success,
				onChange = function(nextChecked: boolean)
					setMuted(nextChecked)
					if props.onToggleMute ~= nil then
						props.onToggleMute(nextChecked)
					end
				end,
			},
		},

		ui.Slider {
			tag = "drums_slider",
			h = 24,
			text = "DRUMS",
			min = 0,
			max = 1,
			value = drums,
			track = theme.colors.track,
			fill = theme.colors.primaryHover,
			onChange = function(nextVal: number)
				setDrums(nextVal)
				if props.onDrumsChange ~= nil then
					props.onDrumsChange(nextVal)
				end
			end,
		},
	}
end

local function createHudElement(props: HudProps, customTheme: ui.Theme?): any
	return React.createElement(ui.ThemeProvider, { theme = customTheme }, React.createElement(MissionHud, props))
end

return {
	MissionHud = MissionHud,
	createHudElement = createHudElement,
}
