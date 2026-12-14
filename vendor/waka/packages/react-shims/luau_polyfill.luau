--!strict
-- SPDX-License-Identifier: Apache-2.0
-- Deterministic pure-Luau shim for @pkg/@jsdotlua/luau-polyfill (U0, DR-W-0014).
-- Zero wall-clock access; timers route through Waka's deterministic tick-clock `task` shim.

export type Object = { [any]: any }
export type Array<T> = { [number]: T }
export type Set<T> = { [any]: any }
export type Map<K, V> = { [any]: any }
export type WeakMap<K, V> = { [any]: any }
export type Timeout = any
export type Error = {
	name: string,
	message: string,
	stack: string?,
}

local None = newproxy(true)
local noneMt = getmetatable(None)
noneMt.__tostring = function()
	return "Object.None"
end

local ObjectMod: { [string]: any } = {
	None = None,
}

function ObjectMod.assign(target: { [any]: any }, ...: { [any]: any }?): { [any]: any }
	local n = select("#", ...)
	for i = 1, n do
		local src = select(i, ...)
		if src ~= nil and type(src) == "table" then
			for k, v in pairs(src) do
				if v == None then
					target[k] = nil
				else
					target[k] = v
				end
			end
		end
	end
	return target
end

function ObjectMod.keys(t: any): { any }
	local out = {}
	if type(t) == "table" then
		for k in pairs(t) do
			table.insert(out, k)
		end
	elseif type(t) == "string" then
		for i = 1, #t do
			table.insert(out, tostring(i))
		end
	end
	return out
end

function ObjectMod.values(t: any): { any }
	local out = {}
	if type(t) == "table" then
		for _, v in pairs(t) do
			table.insert(out, v)
		end
	end
	return out
end

function ObjectMod.entries(t: any): { { any } }
	local out = {}
	if type(t) == "table" then
		for k, v in pairs(t) do
			table.insert(out, { k, v })
		end
	end
	return out
end

function ObjectMod.is(a: any, b: any): boolean
	if a == b then
		return a ~= 0 or (1 / a == 1 / b)
	end
	return a ~= a and b ~= b
end

function ObjectMod.freeze<T>(t: T): T
	if type(t) == "table" and not table.isfrozen(t :: any) then
		table.freeze(t :: any)
	end
	return t
end

function ObjectMod.seal<T>(t: T): T
	return t
end

function ObjectMod.preventExtensions<T>(t: T): T
	return t
end

local ArrayMod: { [string]: any } = {}

function ArrayMod.isArray(value: any): boolean
	if type(value) ~= "table" then
		return false
	end
	local count = 0
	local maxIdx = 0
	for k in pairs(value) do
		if type(k) ~= "number" or k <= 0 or math.floor(k) ~= k then
			return false
		end
		count += 1
		if k > maxIdx then
			maxIdx = k
		end
	end
	return count == maxIdx
end

function ArrayMod.slice(arr: { any }, startIdx: number?, endIdx: number?): { any }
	local len = #arr
	local s = startIdx or 1
	local e = endIdx or (len + 1)
	if s < 0 then
		s = math.max(len + s + 1, 1)
	end
	if e < 0 then
		e = math.max(len + e + 1, 1)
	end
	local out = {}
	for i = s, math.min(e - 1, len) do
		table.insert(out, arr[i])
	end
	return out
end

function ArrayMod.concat(arr: { any }, ...: any): { any }
	local out = {}
	for i = 1, #arr do
		table.insert(out, arr[i])
	end
	local n = select("#", ...)
	for a = 1, n do
		local item = select(a, ...)
		if ArrayMod.isArray(item) then
			for i = 1, #item do
				table.insert(out, item[i])
			end
		elseif item ~= nil then
			table.insert(out, item)
		end
	end
	return out
end

function ArrayMod.indexOf(arr: { any }, target: any, fromIndex: number?): number
	local start = fromIndex or 1
	for i = start, #arr do
		if arr[i] == target then
			return i
		end
	end
	return -1
end

function ArrayMod.includes(arr: { any }, target: any, fromIndex: number?): boolean
	return ArrayMod.indexOf(arr, target, fromIndex) ~= -1
end

function ArrayMod.forEach(arr: { any }, fn: (any, number, { any }) -> ())
	for i = 1, #arr do
		fn(arr[i], i, arr)
	end
end

function ArrayMod.map(arr: { any }, fn: (any, number, { any }) -> any): { any }
	local out = {}
	for i = 1, #arr do
		out[i] = fn(arr[i], i, arr)
	end
	return out
end

function ArrayMod.filter(arr: { any }, fn: (any, number, { any }) -> boolean): { any }
	local out = {}
	for i = 1, #arr do
		if fn(arr[i], i, arr) then
			table.insert(out, arr[i])
		end
	end
	return out
end

function ArrayMod.join(arr: { any }, sep: string?): string
	local parts = {}
	for i = 1, #arr do
		parts[i] = tostring(arr[i])
	end
	return table.concat(parts, sep or ",")
end

function ArrayMod.sort(arr: { any }, cmp: ((any, any) -> number)?): { any }
	if cmp then
		table.sort(arr, function(a, b)
			return cmp(a, b) < 0
		end)
	else
		table.sort(arr, function(a, b)
			return tostring(a) < tostring(b)
		end)
	end
	return arr
end

function ArrayMod.splice(arr: { any }, startIdx: number, deleteCount: number?, ...: any): { any }
	local len = #arr
	local s = startIdx
	if s < 0 then
		s = math.max(len + s + 1, 1)
	elseif s > len + 1 then
		s = len + 1
	end
	local dc = if deleteCount == nil then (len - s + 1) else math.max(0, math.min(deleteCount, len - s + 1))
	local removed = {}
	for _ = 1, dc do
		local rem = table.remove(arr, s)
		if rem ~= nil then
			table.insert(removed, rem)
		end
	end
	local insCount = select("#", ...)
	for i = 1, insCount do
		table.insert(arr, s + i - 1, select(i, ...))
	end
	return removed
end

function ArrayMod.from(src: any, mapFn: ((any, number) -> any)?): { any }
	local out = {}
	if type(src) == "table" then
		if src._array then
			for i = 1, #src._array do
				local v = src._array[i]
				out[i] = if mapFn then mapFn(v, i) else v
			end
		else
			for i = 1, #src do
				local v = src[i]
				out[i] = if mapFn then mapFn(v, i) else v
			end
		end
	end
	return out
end

function ArrayMod.shift(arr: { any }): any
	return table.remove(arr, 1)
end

-- Set (insertion-ordered for deterministic iteration!)
local SetCls: { [string]: any } = {}
SetCls.__index = SetCls
function SetCls.new(initial: any?): any
	local self: any = setmetatable({ _map = {}, _array = {}, size = 0 }, SetCls)
	if type(initial) == "table" then
		if initial._array then
			for i = 1, #initial._array do
				self:add(initial._array[i])
			end
		else
			for i = 1, #initial do
				self:add(initial[i])
			end
		end
	end
	return self
end
function SetCls:add(v: any): any
	if not self._map[v] then
		self._map[v] = true
		table.insert(self._array, v)
		self.size = #self._array
	end
	return self
end
function SetCls:has(v: any): boolean
	return self._map[v] == true
end
function SetCls:delete(v: any): boolean
	if not self._map[v] then
		return false
	end
	self._map[v] = nil
	for i = 1, #self._array do
		if self._array[i] == v then
			table.remove(self._array, i)
			break
		end
	end
	self.size = #self._array
	return true
end
function SetCls:clear()
	table.clear(self._map)
	table.clear(self._array)
	self.size = 0
end
function SetCls:forEach(fn: (any, any, any) -> ())
	for i = 1, #self._array do
		local v = self._array[i]
		fn(v, v, self)
	end
end
function SetCls:__iter(): () -> (number?, any)
	local i = 0
	return function(): (number?, any)
		i += 1
		if i <= #self._array then
			return i, self._array[i]
		end
		return nil, nil
	end
end

-- Map (insertion-ordered for deterministic iteration!)
local MapCls: { [string]: any } = {}
MapCls.__index = MapCls
function MapCls.new(initial: any?): any
	local self: any = setmetatable({ _map = {}, _keys = {}, size = 0 }, MapCls)
	if type(initial) == "table" then
		for i = 1, #initial do
			local pair = initial[i]
			if type(pair) == "table" then
				self:set(pair[1], pair[2])
			end
		end
	end
	return self
end
function MapCls:set(k: any, v: any): any
	if self._map[k] == nil then
		table.insert(self._keys, k)
	end
	self._map[k] = if v == nil then None else v
	self.size = #self._keys
	return self
end
function MapCls:get(k: any): any
	local v = self._map[k]
	if v == None then
		return nil
	end
	return v
end
function MapCls:has(k: any): boolean
	return self._map[k] ~= nil
end
function MapCls:delete(k: any): boolean
	if self._map[k] == nil then
		return false
	end
	self._map[k] = nil
	for i = 1, #self._keys do
		if self._keys[i] == k then
			table.remove(self._keys, i)
			break
		end
	end
	self.size = #self._keys
	return true
end
function MapCls:clear()
	table.clear(self._map)
	table.clear(self._keys)
	self.size = 0
end
function MapCls:forEach(fn: (any, any, any) -> ())
	for i = 1, #self._keys do
		local k = self._keys[i]
		fn(self:get(k), k, self)
	end
end
function MapCls:__iter(): () -> (number?, any)
	local i = 0
	return function(): (number?, any)
		i += 1
		if i <= #self._keys then
			local k = self._keys[i]
			return i, { k, self:get(k) }
		end
		return nil, nil
	end
end

-- WeakMap (weak-keyed table)
local WeakMapCls: { [string]: any } = {}
WeakMapCls.__index = WeakMapCls
function WeakMapCls.new(): any
	local backing = setmetatable({}, { __mode = "k" })
	return setmetatable({ _weak = backing }, WeakMapCls)
end
function WeakMapCls:get(k: any): any
	return self._weak[k]
end
function WeakMapCls:set(k: any, v: any): any
	self._weak[k] = v
	return self
end
function WeakMapCls:has(k: any): boolean
	return self._weak[k] ~= nil
end
function WeakMapCls:delete(k: any): boolean
	local had = self._weak[k] ~= nil
	self._weak[k] = nil
	return had
end

-- Error
local ErrorCls: { [string]: any } = {}
ErrorCls.__index = ErrorCls
ErrorCls.__tostring = function(self: any)
	if self.message and self.message ~= "" then
		return tostring(self.name) .. ": " .. tostring(self.message)
	end
	return tostring(self.name)
end
function ErrorCls.new(message: string?): any
	return setmetatable({
		name = "Error",
		message = message or "",
		stack = debug.traceback(message or "", 2),
	}, ErrorCls)
end
setmetatable(ErrorCls, {
	__call = function(_, message: string?)
		return ErrorCls.new(message)
	end,
})

-- Symbol
local globalRegistry: { [string]: any } = {}
local SymbolMod: { [string]: any } = {}
local function makeSymbol(name: string?): any
	local s = newproxy(true)
	local mt = getmetatable(s)
	local label = "Symbol(" .. tostring(name or "") .. ")"
	mt.__tostring = function()
		return label
	end
	return s
end
setmetatable(SymbolMod, {
	__call = function(_, name: string?)
		return makeSymbol(name)
	end,
})
function SymbolMod.for_(name: string): any
	local existing = globalRegistry[name]
	if existing ~= nil then
		return existing
	end
	local s = makeSymbol(name)
	globalRegistry[name] = s
	return s
end

-- Number & Boolean & util & console
local NumberMod = {
	MAX_SAFE_INTEGER = 9007199254740991,
	MIN_SAFE_INTEGER = -9007199254740991,
	NaN = 0 / 0,
	isNaN = function(v: any): boolean
		return type(v) == "number" and v ~= v
	end,
	isFinite = function(v: any): boolean
		return type(v) == "number" and v == v and v ~= math.huge and v ~= -math.huge
	end,
	isInteger = function(v: any): boolean
		return type(v) == "number" and v == v and v ~= math.huge and v ~= -math.huge and math.floor(v) == v
	end,
}

local BooleanMod = {
	toJSBoolean = function(v: any): boolean
		if v == nil or v == false or v == 0 or v == "" then
			return false
		end
		if type(v) == "number" and v ~= v then
			return false
		end
		return true
	end,
}

local consoleMod: { [string]: (...any) -> () } = {
	log = function(...: any) end,
	info = function(...: any) end,
	warn = function(...: any)
		warn(...)
	end,
	error = function(...: any)
		warn(...)
	end,
	debug = function(...: any) end,
	group = function(...: any) end,
	groupCollapsed = function(...: any) end,
	groupEnd = function(...: any) end,
}

local utilMod = {
	inspect = function(v: any): string
		return tostring(v)
	end,
}

local function setTimeout(fn: (...any) -> (), delayMs: number?, ...: any): number
	local sec = (delayMs or 0) / 1000.0
	return task.delay(sec, fn, ...) :: number
end

local function clearTimeout(id: any)
	if id ~= nil then
		task.cancel(id)
	end
end

local function instanceof(obj: any, cls: any): boolean
	if type(obj) ~= "table" or type(cls) ~= "table" then
		return false
	end
	local mt = getmetatable(obj)
	while mt ~= nil do
		if mt == cls or mt.__index == cls then
			return true
		end
		mt = getmetatable(mt)
	end
	return false
end

return {
	Object = ObjectMod,
	Array = ArrayMod,
	Set = SetCls,
	Map = MapCls,
	WeakMap = WeakMapCls,
	Error = ErrorCls,
	Symbol = SymbolMod,
	Number = NumberMod,
	Boolean = BooleanMod,
	console = consoleMod,
	util = utilMod,
	setTimeout = setTimeout,
	clearTimeout = clearTimeout,
	instanceof = instanceof,
}
