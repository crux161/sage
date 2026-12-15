--!strict
-- Compile-time declaration for the MarbleCourse HUD module.
--
-- The real HUD (scripts/marble_hud.luau) is a pure-Luau React-Lua package
-- compiled in package mode (`fude build --package`). Waka modules cannot
-- type-check the React-Lua dependency stack in Waka mode, so the build aliases
-- `@hud` to this declaration for `fude check/build` of the Waka driver, while
-- the host aliases `@hud` to the compiled `scripts/marble_hud` module at
-- runtime. Keep this interface in sync with marble_hud.luau.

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

export type Hud = {
	update: (HudState) -> (),
}

local M: Hud = ({} :: any) :: Hud

return M
