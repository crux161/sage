--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/save: First-party persistence, checkpoint & best-time API over SAGEBIN1 save slots.

local sage = require("@sage")
local Schema = require("./schema")

export type SaveValue = Schema.SaveValue
export type SaveRecord = Schema.SaveRecord

export type SaveHost = {
	write: (string, string) -> boolean,
	read: (string) -> string,
	exists: (string) -> boolean,
	delete: (string) -> boolean,
}

export type SaveSlotSummary = {
	slot: string,
	exists: boolean,
	scene: string,
	zone: string,
	label: string,
	coins: number,
	keys: number,
	elapsedSec: number,
	bestSec: number,
	unlockedDoors: number,
}

local function resolveHost(hostOverride: SaveHost?): SaveHost?
	if hostOverride ~= nil then
		return hostOverride
	end
	local s: any = sage
	if type(s) == "table" and type(s.save) == "table" then
		return s.save :: SaveHost
	end
	return nil
end

local function saveRecord(slot: string, record: SaveRecord, hostOverride: SaveHost?): boolean
	local h = resolveHost(hostOverride)
	if h == nil then
		return false
	end
	return h.write(slot, Schema.encode(record))
end

local function loadRecord(slot: string, hostOverride: SaveHost?): SaveRecord?
	local h = resolveHost(hostOverride)
	if h == nil or not h.exists(slot) then
		return nil
	end
	local raw = h.read(slot)
	return Schema.decode(raw)
end

local function slotExists(slot: string, hostOverride: SaveHost?): boolean
	local h = resolveHost(hostOverride)
	if h == nil then
		return false
	end
	return h.exists(slot)
end

local function deleteSlot(slot: string, hostOverride: SaveHost?): boolean
	local h = resolveHost(hostOverride)
	if h == nil then
		return false
	end
	return h.delete(slot)
end

local function formatDuration(seconds: number): string
	if seconds <= 0 then
		return "--:--"
	end
	local total = math.floor(seconds * 10 + 0.5) / 10
	local mins = math.floor(total / 60)
	local secs = total - mins * 60
	return string.format("%02d:%04.1f", mins, secs)
end

local function inspectSlot(slot: string, hostOverride: SaveHost?): SaveSlotSummary
	local rec = loadRecord(slot, hostOverride)
	if rec == nil then
		return {
			slot = slot,
			exists = false,
			scene = "",
			zone = "",
			label = "EMPTY SLOT",
			coins = 0,
			keys = 0,
			elapsedSec = 0,
			bestSec = 0,
			unlockedDoors = 0,
		}
	end
	return {
		slot = slot,
		exists = true,
		scene = Schema.getString(rec, "scene", "scenes/cove_compass"),
		zone = Schema.getString(rec, "zone", "A"),
		label = Schema.getString(rec, "label", "SAVED RUN"),
		coins = Schema.getNumber(rec, "coins", 0),
		keys = Schema.getNumber(rec, "keys", 0),
		elapsedSec = Schema.getNumber(rec, "elapsed_sec", 0),
		bestSec = Schema.getNumber(rec, "best_sec", 0),
		unlockedDoors = Schema.getNumber(rec, "unlocked_doors", 0),
	}
end

local function updateBestTime(profileSlot: string, levelKey: string, runSeconds: number, hostOverride: SaveHost?): (boolean, number)
	local rec = loadRecord(profileSlot, hostOverride) or {}
	local field = "best_" .. levelKey
	local prev = Schema.getNumber(rec, field, 0)
	if runSeconds > 0 and (prev <= 0 or runSeconds < prev) then
		rec[field] = runSeconds
		saveRecord(profileSlot, rec, hostOverride)
		return true, runSeconds
	end
	return false, prev
end

local function readBestTime(profileSlot: string, levelKey: string, hostOverride: SaveHost?): number
	local rec = loadRecord(profileSlot, hostOverride)
	return Schema.getNumber(rec, "best_" .. levelKey, 0)
end

return {
	encode = Schema.encode,
	decode = Schema.decode,
	getNumber = Schema.getNumber,
	getString = Schema.getString,
	getBool = Schema.getBool,
	saveRecord = saveRecord,
	loadRecord = loadRecord,
	slotExists = slotExists,
	deleteSlot = deleteSlot,
	inspectSlot = inspectSlot,
	updateBestTime = updateBestTime,
	readBestTime = readBestTime,
	formatDuration = formatDuration,
}
