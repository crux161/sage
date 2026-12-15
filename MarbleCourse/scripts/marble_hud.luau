--!strict
-- MarbleCourse React-Lua HUD (pure-Luau package module).
--
-- Built as a declarative React-Lua view over the retained SAGE UI
-- (waka/react-ui). The HUD is a pure presentation view: every value arrives
-- in `state` derived from the committed game state by scripts/hud_driver.waka
-- (timer, coins, speed bar, countdown, fall-out/checkpoint messages and the
-- completion summary). It is called outside speculative transactions, so no
-- retained UI write ever happens inside a Waka transaction.

local ui = require("@pkg/@waka/react-ui")

export type HudState = {
	timer_text: string,
	coins: number,
	coins_total: number,
	speed_ratio: number,
	speed_text: string,
	countdown_text: string,
	message: string,
	summary_title: string,
	summary_lines: { string },
	viewport_w: number,
	viewport_h: number,
	boost: boolean,
	airborne: boolean,
}

local root: any = nil
local last: HudState? = nil

local function sameState(a: HudState, b: HudState): boolean
	if a.timer_text ~= b.timer_text or a.coins ~= b.coins or a.coins_total ~= b.coins_total then
		return false
	end
	if a.speed_ratio ~= b.speed_ratio or a.speed_text ~= b.speed_text then
		return false
	end
	if a.countdown_text ~= b.countdown_text or a.message ~= b.message then
		return false
	end
	if a.summary_title ~= b.summary_title then
		return false
	end
	if a.viewport_w ~= b.viewport_w or a.viewport_h ~= b.viewport_h then
		return false
	end
	if a.boost ~= b.boost or a.airborne ~= b.airborne then
		return false
	end
	if #a.summary_lines ~= #b.summary_lines then
		return false
	end
	for i = 1, #a.summary_lines do
		if a.summary_lines[i] ~= b.summary_lines[i] then
			return false
		end
	end
	return true
end

local function build(state: HudState): any
	local theme: any = ui.defaultTheme
	local colors = theme.colors
	local vw = state.viewport_w
	local vh = state.viewport_h
	local children: { any } = {}

	-- Top-right: run timer and coin counter.
	table.insert(
		children,
		ui.Column {
			tag = "hud_status",
			x = vw - 232,
			y = 12,
			w = 220,
			hMode = "fit",
			pad = 10,
			gap = 4,
			bg = colors.surface,
			border = colors.border,
			ui.Label {
				tag = "hud_timer",
				text = state.timer_text,
				scale = theme.fontScale.title,
				fg = colors.text,
			},
			ui.Label {
				tag = "hud_coins",
				text = "COINS " .. tostring(state.coins) .. "/" .. tostring(state.coins_total),
				scale = theme.fontScale.md,
				fg = colors.accent,
			},
		}
	)

	-- Top-left: speed bar plus boost/airborne state tag.
	local speed_tag = "GROUNDED"
	local speed_fg = colors.text
	local bar_fill = colors.primary
	if state.boost then
		speed_tag = "BOOST"
		speed_fg = colors.warning
		bar_fill = colors.warning
	elseif state.airborne then
		speed_tag = "AIRBORNE"
		bar_fill = colors.warning
	end
	table.insert(
		children,
		ui.Column {
			tag = "hud_speed_panel",
			x = 12,
			y = 12,
			w = 244,
			hMode = "fit",
			pad = 10,
			gap = 4,
			bg = colors.surface,
			border = colors.border,
			ui.Label {
				tag = "hud_speed_label",
				text = "SPEED " .. state.speed_text .. " M/S",
				scale = theme.fontScale.md,
				fg = speed_fg,
			},
			ui.ProgressBar {
				tag = "hud_speed_bar",
				value = state.speed_ratio,
				w = 224,
				h = 12,
				bg = colors.track,
				fill = bar_fill,
			},
			ui.Label {
				tag = "hud_speed_tag",
				text = speed_tag,
				scale = theme.fontScale.sm,
				fg = colors.textMuted,
			},
		}
	)

	-- Centre countdown (3 / 2 / 1 / GO!).
	if state.countdown_text ~= "" then
		table.insert(
			children,
			ui.Label {
				tag = "hud_countdown",
				x = math.floor(vw / 2 - 80),
				y = math.floor(vh * 0.26),
				w = 160,
				h = 64,
				text = state.countdown_text,
				scale = 4,
				fg = colors.accent,
			}
		)
	end

	-- Transient message (fall-out / checkpoint).
	if state.message ~= "" then
		table.insert(
			children,
			ui.Label {
				tag = "hud_message",
				x = math.floor(vw / 2 - 190),
				y = vh - 72,
				w = 380,
				h = 24,
				text = state.message,
				scale = 1.5,
				fg = colors.warning,
			}
		)
	end

	-- Completion summary, frozen until R.
	if state.summary_title ~= "" then
		local lines: { any } = {
			ui.Label {
				tag = "hud_summary_title",
				text = state.summary_title,
				scale = theme.fontScale.title,
				fg = colors.accent,
			},
		}
		for i = 1, #state.summary_lines do
			table.insert(
				lines,
				ui.Label {
					key = "summary_line_" .. tostring(i),
					tag = "hud_summary_line_" .. tostring(i),
					text = state.summary_lines[i],
					scale = theme.fontScale.md,
					fg = colors.text,
				}
			)
		end
		table.insert(
			lines,
			ui.Label {
				tag = "hud_summary_hint",
				text = "PRESS R TO RESTART",
				scale = theme.fontScale.sm,
				fg = colors.textMuted,
			}
		)
		table.insert(
			children,
			ui.Column {
				tag = "hud_summary",
				x = math.floor(vw / 2 - 170),
				y = math.floor(vh * 0.36),
				w = 340,
				hMode = "fit",
				pad = 16,
				gap = 6,
				bg = colors.surface,
				border = colors.accent,
				lines,
			}
		)
	end

	return ui.Panel {
		tag = "hud_root",
		x = 0,
		y = 0,
		w = vw,
		h = vh,
		mode = "manual",
		bg = colors.transparent,
		border = colors.transparent,
		children = children,
	}
end

local M = {}

-- Updates the HUD from a committed-state snapshot. Creates the React-Lua root
-- on first use; identical snapshots do not re-render.
function M.update(state: HudState)
	if state.viewport_w <= 0 or state.viewport_h <= 0 then
		return
	end
	if root == nil then
		root = ui.createRoot()
	end
	if last ~= nil and sameState(last :: HudState, state) then
		return
	end
	last = state
	root.render(build(state))
end

return M
