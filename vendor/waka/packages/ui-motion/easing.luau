--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-motion: Deterministic easing curves and interpolation helpers.

export type EaseFn = (number) -> number
export type ColorRGBA = { number }

local function clamp01(t: number): number
	if t < 0 then
		return 0
	elseif t > 1 then
		return 1
	end
	return t
end

local function linear(t: number): number
	return clamp01(t)
end

local function easeInQuad(t: number): number
	local x = clamp01(t)
	return x * x
end

local function easeOutQuad(t: number): number
	local x = clamp01(t)
	return 1 - (1 - x) * (1 - x)
end

local function easeInOutQuad(t: number): number
	local x = clamp01(t)
	if x < 0.5 then
		return 2 * x * x
	end
	local u = -2 * x + 2
	return 1 - (u * u) * 0.5
end

local function easeOutCubic(t: number): number
	local x = 1 - clamp01(t)
	return 1 - x * x * x
end

local function easeInOutCubic(t: number): number
	local x = clamp01(t)
	if x < 0.5 then
		return 4 * x * x * x
	end
	local u = -2 * x + 2
	return 1 - (u * u * u) * 0.5
end

local function easeOutBack(t: number): number
	local x = clamp01(t)
	local c1 = 1.70158
	local c3 = c1 + 1
	local u = x - 1
	return 1 + c3 * u * u * u + c1 * u * u
end

local function lerp(a: number, b: number, t: number): number
	return a + (b - a) * t
end

local function lerpColor(a: ColorRGBA, b: ColorRGBA, t: number): ColorRGBA
	local u = clamp01(t)
	return {
		lerp(a[1] or 0, b[1] or 0, u),
		lerp(a[2] or 0, b[2] or 0, u),
		lerp(a[3] or 0, b[3] or 0, u),
		lerp(if a[4] ~= nil then a[4] else 1, if b[4] ~= nil then b[4] else 1, u),
	}
end

return {
	clamp01 = clamp01,
	linear = linear,
	easeInQuad = easeInQuad,
	easeOutQuad = easeOutQuad,
	easeInOutQuad = easeInOutQuad,
	easeOutCubic = easeOutCubic,
	easeInOutCubic = easeInOutCubic,
	easeOutBack = easeOutBack,
	lerp = lerp,
	lerpColor = lerpColor,
}
