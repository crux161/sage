--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-motion: Deterministic tick-clock damped springs and tweens (DR-W-0019).
-- Uses Waka's deterministic tick clock (os.clock) — zero wall clocks or nondeterminism.

local ui = require("@pkg/@waka/react-ui")
local React = ui.React
local Easing = require("./easing")

export type SpringConfig = {
	stiffness: number?,
	damping: number?,
	mass: number?,
	precision: number?,
}

export type SpringState = {
	value: number,
	velocity: number,
	target: number,
	settled: boolean,
}

local presets = {
	stiff = { stiffness = 300, damping = 28, mass = 1, precision = 0.001 },
	snappy = { stiffness = 220, damping = 22, mass = 1, precision = 0.001 },
	gentle = { stiffness = 120, damping = 18, mass = 1, precision = 0.001 },
	bouncy = { stiffness = 200, damping = 12, mass = 1, precision = 0.001 },
}

local function createSpring(initial: number, target: number?): SpringState
	local tgt = if target ~= nil then target else initial
	return {
		value = initial,
		velocity = 0,
		target = tgt,
		settled = math.abs(tgt - initial) <= 0.001,
	}
end

-- Semi-implicit Euler step clamped to max 1/30s substeps for unconditional determinism.
local function stepSpring(state: SpringState, dt: number, cfg: SpringConfig?): SpringState
	if dt <= 0 then
		return state
	end
	local c = if cfg ~= nil then cfg else presets.snappy
	local k = if c.stiffness ~= nil then c.stiffness else 220
	local d = if c.damping ~= nil then c.damping else 22
	local m = if c.mass ~= nil and c.mass > 0 then c.mass else 1
	local eps = if c.precision ~= nil and c.precision > 0 then c.precision else 0.001

	local val = state.value
	local vel = state.velocity
	local tgt = state.target
	local rem = dt
	local maxStep = 1 / 60

	while rem > 1e-6 do
		local h = if rem > maxStep then maxStep else rem
		local force = -k * (val - tgt) - d * vel
		local accel = force / m
		vel += accel * h
		val += vel * h
		rem -= h
	end

	if math.abs(tgt - val) <= eps and math.abs(vel) <= eps then
		return {
			value = tgt,
			velocity = 0,
			target = tgt,
			settled = true,
		}
	end

	return {
		value = val,
		velocity = vel,
		target = tgt,
		settled = false,
	}
end

local function isSettled(state: SpringState): boolean
	return state.settled
end

-- Pure deterministic spring hook advanced explicitly by tick clock `nowSec`
-- (or os.clock() on each render commit, matching Waka's fixed-step tick model).
local function useSpring(target: number, cfg: SpringConfig?, nowSec: number?): number
	local tNow = if nowSec ~= nil then nowSec else os.clock()
	local stateRef = React.useRef(createSpring(target, target))
	local lastTimeRef = React.useRef(tNow)

	local cur = stateRef.current :: SpringState
	local dt = tNow - (lastTimeRef.current :: number)
	lastTimeRef.current = tNow

	if cur.target ~= target then
		cur = {
			value = cur.value,
			velocity = cur.velocity,
			target = target,
			settled = false,
		}
	end
	if dt > 0 and not cur.settled then
		cur = stepSpring(cur, dt, cfg)
	end
	stateRef.current = cur
	return cur.value
end

-- Pure deterministic tween hook evaluated on tick clock `nowSec` (or os.clock()).
local function useTween(target: number, durationSec: number, easeFn: Easing.EaseFn?, nowSec: number?): number
	local tNow = if nowSec ~= nil then nowSec else os.clock()
	local ease: Easing.EaseFn = if easeFn ~= nil then easeFn else Easing.easeOutCubic
	local ref = React.useRef({
		from = target,
		to = target,
		startTime = tNow,
		current = target,
	})
	local st = ref.current :: any
	if st.to ~= target then
		st.from = st.current
		st.to = target
		st.startTime = tNow
	end
	if durationSec <= 0 then
		st.current = target
	else
		local elapsed = tNow - st.startTime
		local p = Easing.clamp01(elapsed / durationSec)
		st.current = Easing.lerp(st.from, st.to, ease(p))
	end
	return st.current
end

return {
	presets = presets,
	createSpring = createSpring,
	stepSpring = stepSpring,
	isSettled = isSettled,
	useSpring = useSpring,
	useTween = useTween,
}
