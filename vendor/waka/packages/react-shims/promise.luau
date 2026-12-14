--!strict
-- SPDX-License-Identifier: Apache-2.0
-- Minimal deterministic shim for @pkg/@jsdotlua/promise (U0, DR-W-0014).

local Promise: { [string]: any } = {}
Promise.__index = Promise

function Promise.is(value: any): boolean
	return type(value) == "table" and getmetatable(value) == Promise
end

function Promise.resolve(value: any): any
	return setmetatable({ _resolved = true, _value = value }, Promise)
end

function Promise.reject(err: any): any
	return setmetatable({ _rejected = true, _err = err }, Promise)
end

function Promise:andThen(onFulfilled: ((any) -> any)?, onRejected: ((any) -> any)?): any
	if self._resolved and onFulfilled then
		return Promise.resolve(onFulfilled(self._value))
	elseif self._rejected and onRejected then
		return Promise.resolve(onRejected(self._err))
	end
	return self
end

return Promise
