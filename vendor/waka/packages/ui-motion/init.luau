--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-motion: Deterministic tick-clock springs, tweens, and easing curves.

local Easing = require("./easing")
local Spring = require("./spring")

export type EaseFn = Easing.EaseFn
export type ColorRGBA = Easing.ColorRGBA
export type SpringConfig = Spring.SpringConfig
export type SpringState = Spring.SpringState

return {
	clamp01 = Easing.clamp01,
	linear = Easing.linear,
	easeInQuad = Easing.easeInQuad,
	easeOutQuad = Easing.easeOutQuad,
	easeInOutQuad = Easing.easeInOutQuad,
	easeOutCubic = Easing.easeOutCubic,
	easeInOutCubic = Easing.easeInOutCubic,
	easeOutBack = Easing.easeOutBack,
	lerp = Easing.lerp,
	lerpColor = Easing.lerpColor,

	presets = Spring.presets,
	createSpring = Spring.createSpring,
	stepSpring = Spring.stepSpring,
	isSettled = Spring.isSettled,
	useSpring = Spring.useSpring,
	useTween = Spring.useTween,
}
