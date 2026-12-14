--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/save: Deterministic pure-Luau versioned save-schema encoder/decoder.
-- Encodes flat typed records (strings, numbers, booleans, string arrays) into a
-- canonical line-delimited payload that the host wraps inside a SAGEBIN1 container.

export type SaveValue = string | number | boolean
export type SaveRecord = { [string]: SaveValue }

local MAGIC = "WAKA_SAVE_V1"

local function escapeStr(s: string): string
	local out = string.gsub(s, "\\", "\\\\")
	out = string.gsub(out, "\n", "\\n")
	out = string.gsub(out, "\r", "\\r")
	out = string.gsub(out, "=", "\\e")
	return out
end

local function unescapeStr(s: string): string
	local out = string.gsub(s, "\\e", "=")
	out = string.gsub(out, "\\r", "\r")
	out = string.gsub(out, "\\n", "\n")
	out = string.gsub(out, "\\\\", "\\")
	return out
end

local function encode(record: SaveRecord): string
	local keys: { string } = {}
	for k in pairs(record) do
		if type(k) == "string" then
			table.insert(keys, k)
		end
	end
	table.sort(keys)

	local lines: { string } = { MAGIC }
	for i = 1, #keys do
		local k = keys[i]
		local v: any = record[k]
		local tv = type(v)
		if tv == "number" then
			table.insert(lines, "n:" .. escapeStr(k) .. "=" .. string.format("%.6g", v))
		elseif tv == "boolean" then
			table.insert(lines, "b:" .. escapeStr(k) .. "=" .. (if v then "1" else "0"))
		elseif tv == "string" then
			table.insert(lines, "s:" .. escapeStr(k) .. "=" .. escapeStr(v))
		end
	end
	return table.concat(lines, "\n") .. "\n"
end

local function decode(payload: string?): SaveRecord?
	if payload == nil or payload == "" then
		return nil
	end
	local firstNl = string.find(payload, "\n", 1, true)
	local header = if firstNl ~= nil then string.sub(payload, 1, firstNl - 1) else payload
	if header ~= MAGIC then
		return nil
	end

	local out: SaveRecord = {}
	local pos = if firstNl ~= nil then firstNl + 1 else #payload + 1
	while pos <= #payload do
		local nl = string.find(payload, "\n", pos, true)
		local line = if nl ~= nil then string.sub(payload, pos, nl - 1) else string.sub(payload, pos)
		pos = if nl ~= nil then nl + 1 else #payload + 1

		if #line >= 4 and string.sub(line, 2, 2) == ":" then
			local tag = string.sub(line, 1, 1)
			local eq = string.find(line, "=", 3, true)
			if eq ~= nil then
				local rawK = string.sub(line, 3, eq - 1)
				local rawV = string.sub(line, eq + 1)
				local k = unescapeStr(rawK)
				if tag == "n" then
					local num = tonumber(rawV)
					if num ~= nil then
						out[k] = num
					end
				elseif tag == "b" then
					out[k] = (rawV == "1")
				elseif tag == "s" then
					out[k] = unescapeStr(rawV)
				end
			end
		end
	end
	return out
end

local function getNumber(rec: SaveRecord?, key: string, fallback: number): number
	if rec == nil then
		return fallback
	end
	local v: any = rec[key]
	return if type(v) == "number" then v else fallback
end

local function getString(rec: SaveRecord?, key: string, fallback: string): string
	if rec == nil then
		return fallback
	end
	local v: any = rec[key]
	return if type(v) == "string" then v else fallback
end

local function getBool(rec: SaveRecord?, key: string, fallback: boolean): boolean
	if rec == nil then
		return fallback
	end
	local v: any = rec[key]
	return if type(v) == "boolean" then v else fallback
end

return {
	MAGIC = MAGIC,
	encode = encode,
	decode = decode,
	getNumber = getNumber,
	getString = getString,
	getBool = getBool,
}
