--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-shell: Reusable RPG/Adventure System Menu framework with sidebar rail,
-- built-in PARTY / INVENTORY / SKILLS / EQUIP / SAVE / EXIT sections, and
-- integrated OK/Cancel confirmation submenu.

local ui = require("@pkg/@waka/react-ui")
local kit = require("@pkg/@waka/ui-kit")
local Confirm = require("./confirm")
local React = ui.React

export type SystemMenuSection = {
	id: string,
	label: string,
	badge: string?,
	variant: string?,
	render: (Confirm.ConfirmFlow) -> any,
}

export type SystemMenuProps = {
	tag: string?,
	title: string?,
	sections: { SystemMenuSection },
	initialSection: string?,
	statusLine: string?,
	viewportW: number?,
	viewportH: number?,
	onClose: () -> (),
}

local function SystemMenuShell(props: SystemMenuProps)
	local theme = ui.useTheme()
	local vw = props.viewportW or 640
	local vh = props.viewportH or 400
	local defaultId = props.initialSection
		or (if #props.sections > 0 then props.sections[1].id else "party")
	local activeId, setActiveId = React.useState(defaultId)
	local confirm = Confirm.useConfirmFlow()

	local activeSec: SystemMenuSection? = nil
	local navItems: { kit.MenuListItem } = {}
	for i = 1, #props.sections do
		local sec = props.sections[i]
		if sec.id == activeId then
			activeSec = sec
		end
		table.insert(navItems, {
			id = sec.id,
			label = sec.label,
			badge = sec.badge,
			variant = sec.variant,
			tag = "sys_tab_" .. sec.id,
		})
	end
	if activeSec == nil and #props.sections > 0 then
		activeSec = props.sections[1]
	end

	local modalW = math.min(596, vw - 24)
	local modalH = math.min(352, vh - 24)
	local bodyH = modalH - 86

	return ui.Panel {
		tag = "system_menu_root",
		x = 0,
		y = 0,
		w = vw,
		h = vh,
		mode = "manual",
		absolute = true,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,

		React.createElement(kit.Modal, {
			tag = props.tag or "shell_system_modal",
			title = props.title or "SYSTEM MENU",
			w = modalW,
			h = modalH,
			viewportW = vw,
			viewportH = vh,
			closeTag = "sys_close_btn",
			onClose = props.onClose,
		}, ui.Column {
			h = bodyH,
			align = "stretch",
			gap = 8,
			bg = theme.colors.transparent,
			border = theme.colors.transparent,

			ui.Row {
				h = bodyH - 22,
				gap = 10,
				align = "stretch",
				bg = theme.colors.transparent,
				border = theme.colors.transparent,

				-- Left section rail
				ui.Panel {
					tag = "sys_nav_rail",
					w = 148,
					h = bodyH - 22,
					dir = "column",
					align = "stretch",
					gap = 5,
					pad = 6,
					bg = theme.colors.bg,
					border = theme.colors.border,
					React.createElement(kit.MenuList, {
						tag = "sys_menu_list",
						items = navItems,
						selectedId = if activeSec ~= nil then activeSec.id else nil,
						itemHeight = 28,
						gap = 5,
						onSelect = function(id: string)
							setActiveId(id)
						end,
					}) :: any,
				},

				-- Right active section content
				ui.Panel {
					tag = "sys_content_pane",
					grow = 1,
					h = bodyH - 22,
					dir = "column",
					align = "stretch",
					gap = 6,
					pad = 8,
					bg = theme.colors.bg,
					border = theme.colors.border,
					if activeSec ~= nil then activeSec.render(confirm) else nil,
				},
			},

			ui.Row {
				h = 16,
				align = "center",
				justify = "space_between",
				bg = theme.colors.transparent,
				border = theme.colors.transparent,
				ui.Label {
					text = props.statusLine or "SELECT AN ACTION TO CONFIRM (OK / CANCEL) | ESC: CLOSE",
					scale = theme.fontScale.sm,
					fg = theme.colors.textMuted,
				},
			},
		}) :: any,

		React.createElement(Confirm.ConfirmOverlay, {
			request = confirm.pending,
			viewportW = vw,
			viewportH = vh,
			onConfirm = confirm.accept,
			onCancel = confirm.cancel,
		}) :: any,
	}
end

-- =========================================================================
-- First-Party Reusable RPG / Adventure Section Templates
-- =========================================================================

export type PartyMember = {
	id: string,
	name: string,
	role: string,
	level: number,
	hp: number,
	maxHp: number,
	mp: number,
	maxMp: number,
	atk: number,
	def: number,
}

export type PartySectionProps = {
	members: { PartyMember },
	confirm: Confirm.ConfirmFlow,
	onHealMember: ((PartyMember) -> ())?,
}

local function PartySection(props: PartySectionProps)
	local theme = ui.useTheme()
	local cards: { any } = {
		ui.Label {
			key = "__party_hdr",
			text = "ACTIVE EXPEDITION PARTY",
			scale = theme.fontScale.md,
			fg = theme.colors.accent,
		},
	}

	for i = 1, #props.members do
		local m = props.members[i]
		local needsHeal = m.hp < m.maxHp
		table.insert(cards, ui.Panel {
			key = m.id,
			tag = "party_card_" .. m.id,
			hMode = "fit",
			dir = "column",
			align = "stretch",
			gap = 3,
			pad = 6,
			bg = theme.colors.surface,
			border = theme.colors.border,
			ui.Row {
				h = 18,
				align = "center",
				justify = "space_between",
				bg = theme.colors.transparent,
				border = theme.colors.transparent,
				ui.Label {
					text = m.name .. " - " .. m.role,
					scale = theme.fontScale.sm,
					fg = theme.colors.text,
				},
				ui.Label {
					text = "LV." .. tostring(m.level) .. " ATK:" .. tostring(m.atk) .. " DEF:" .. tostring(m.def),
					scale = theme.fontScale.sm,
					fg = theme.colors.accent,
				},
			},
			ui.Row {
				h = 14,
				gap = 6,
				align = "center",
				bg = theme.colors.transparent,
				border = theme.colors.transparent,
				ui.Label {
					text = "HP " .. tostring(m.hp) .. "/" .. tostring(m.maxHp),
					scale = theme.fontScale.sm,
					fg = theme.colors.success,
				},
				ui.ProgressBar {
					grow = 1,
					h = 10,
					value = if m.maxHp > 0 then math.clamp(m.hp / m.maxHp, 0, 1) else 0,
					bg = theme.colors.track,
					fill = theme.colors.success,
				},
				ui.Label {
					text = "MP " .. tostring(m.mp) .. "/" .. tostring(m.maxMp),
					scale = theme.fontScale.sm,
					fg = theme.colors.primaryHover,
				},
				if props.onHealMember ~= nil
					then React.createElement(kit.Button, {
						tag = "party_heal_" .. m.id,
						label = "HEAL",
						variant = if needsHeal then "primary" else "secondary",
						disabled = not needsHeal,
						w = 56,
						h = 18,
						onClick = function()
							local fn = props.onHealMember
							if fn ~= nil then
								props.confirm.ask({
									title = "CONFIRM FIELD HEAL",
									message = "RESTORE " .. m.name .. " TO FULL HP?",
									detail = "USES 1 SUNLIT TONIC OR CAMP REST.",
									confirmLabel = "OK",
									cancelLabel = "CANCEL",
									tone = "primary",
									onConfirm = function() fn(m) end,
								})
							end
						end,
					}) :: any
					else nil,
			},
		})
	end

	return ui.Column {
		hMode = "fit",
		align = "stretch",
		gap = 6,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,
		cards,
	}
end

export type InventoryItem = {
	id: string,
	name: string,
	qty: number,
	kind: string, -- "consumable" | "key" | "relic"
	desc: string,
}

export type InventorySectionProps = {
	items: { InventoryItem },
	confirm: Confirm.ConfirmFlow,
	onUseItem: ((InventoryItem) -> ())?,
	onDiscardItem: ((InventoryItem) -> ())?,
}

local function InventorySection(props: InventorySectionProps)
	local theme = ui.useTheme()
	local selId, setSelId = React.useState(if #props.items > 0 then props.items[1].id else "")

	local selected: InventoryItem? = nil
	local listItems: { kit.MenuListItem } = {}
	for i = 1, #props.items do
		local it = props.items[i]
		if it.id == selId then
			selected = it
		end
		table.insert(listItems, {
			id = it.id,
			label = it.name,
			badge = "x" .. tostring(it.qty),
			tag = "inv_item_" .. it.id,
		})
	end
	if selected == nil and #props.items > 0 then
		selected = props.items[1]
	end

	return ui.Column {
		hMode = "fit",
		align = "stretch",
		gap = 6,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,

		ui.Label {
			text = "EXPEDITION INVENTORY",
			scale = theme.fontScale.md,
			fg = theme.colors.accent,
		},

		React.createElement(kit.MenuList, {
			tag = "inv_list",
			items = listItems,
			selectedId = if selected ~= nil then selected.id else nil,
			itemHeight = 22,
			gap = 4,
			onSelect = function(id: string) setSelId(id) end,
		}) :: any,

		if selected ~= nil
			then ui.Panel {
				tag = "inv_detail",
				hMode = "fit",
				dir = "column",
				align = "stretch",
				gap = 5,
				pad = 6,
				bg = theme.colors.surface,
				border = theme.colors.border,
				ui.Label {
					text = selected.desc,
					scale = theme.fontScale.sm,
					fg = theme.colors.text,
				},
				ui.Row {
					h = 24,
					gap = 8,
					align = "center",
					bg = theme.colors.transparent,
					border = theme.colors.transparent,
					React.createElement(kit.Button, {
						tag = "inv_use_btn",
						label = "USE ITEM",
						variant = "primary",
						disabled = selected.qty <= 0 or selected.kind == "key" or props.onUseItem == nil,
						grow = 1,
						h = 22,
						onClick = function()
							local it = selected :: InventoryItem
							local fn = props.onUseItem
							if fn ~= nil then
								props.confirm.ask({
									title = "CONFIRM USE ITEM",
									message = "USE " .. it.name .. "?",
									detail = it.desc,
									confirmLabel = "OK",
									cancelLabel = "CANCEL",
									tone = "primary",
									onConfirm = function() fn(it) end,
								})
							end
						end,
					}) :: any,
					React.createElement(kit.Button, {
						tag = "inv_drop_btn",
						label = "DISCARD",
						variant = "danger",
						disabled = selected.qty <= 0 or selected.kind == "key" or props.onDiscardItem == nil,
						w = 96,
						h = 22,
						onClick = function()
							local it = selected :: InventoryItem
							local fn = props.onDiscardItem
							if fn ~= nil then
								props.confirm.ask({
									title = "CONFIRM DISCARD",
									message = "DISCARD 1x " .. it.name .. "?",
									detail = "THIS ITEM WILL BE REMOVED FROM PACK.",
									confirmLabel = "OK",
									cancelLabel = "CANCEL",
									tone = "danger",
									onConfirm = function() fn(it) end,
								})
							end
						end,
					}) :: any,
				},
			}
			else nil,
	}
end

export type SkillEntry = {
	id: string,
	name: string,
	mpCost: number,
	kind: string, -- "ACTIVE" | "PASSIVE"
	desc: string,
	equipped: boolean?,
}

export type SkillsSectionProps = {
	skills: { SkillEntry },
	confirm: Confirm.ConfirmFlow,
	onActivateSkill: ((SkillEntry) -> ())?,
}

local function SkillsSection(props: SkillsSectionProps)
	local theme = ui.useTheme()
	local selId, setSelId = React.useState(if #props.skills > 0 then props.skills[1].id else "")
	local selected: SkillEntry? = nil
	local items: { kit.MenuListItem } = {}
	for i = 1, #props.skills do
		local sk = props.skills[i]
		if sk.id == selId then
			selected = sk
		end
		table.insert(items, {
			id = sk.id,
			label = sk.name,
			badge = if sk.mpCost > 0 then (tostring(sk.mpCost) .. "MP") else sk.kind,
			tag = "skill_item_" .. sk.id,
		})
	end
	if selected == nil and #props.skills > 0 then
		selected = props.skills[1]
	end

	return ui.Column {
		hMode = "fit",
		align = "stretch",
		gap = 6,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,

		ui.Label {
			text = "PARTY SKILLS & ARTS",
			scale = theme.fontScale.md,
			fg = theme.colors.accent,
		},

		React.createElement(kit.MenuList, {
			tag = "skills_list",
			items = items,
			selectedId = if selected ~= nil then selected.id else nil,
			itemHeight = 22,
			gap = 4,
			onSelect = function(id: string) setSelId(id) end,
		}) :: any,

		if selected ~= nil
			then ui.Panel {
				tag = "skill_detail",
				hMode = "fit",
				dir = "column",
				align = "stretch",
				gap = 5,
				pad = 6,
				bg = theme.colors.surface,
				border = theme.colors.border,
				ui.Label {
					text = selected.desc,
					scale = theme.fontScale.sm,
					fg = theme.colors.text,
				},
				React.createElement(kit.Button, {
					tag = "skill_cast_btn",
					label = if selected.equipped then "UNEQUIP / DEACTIVATE" else "CAST / ASSIGN SKILL",
					variant = "primary",
					disabled = props.onActivateSkill == nil,
					h = 24,
					onClick = function()
						local sk = selected :: SkillEntry
						local fn = props.onActivateSkill
						if fn ~= nil then
							props.confirm.ask({
								title = "CONFIRM SKILL",
								message = (if sk.equipped then "DEACTIVATE " else "ACTIVATE ") .. sk.name .. "?",
								detail = "COST: " .. tostring(sk.mpCost) .. " MP (" .. sk.kind .. ")",
								confirmLabel = "OK",
								cancelLabel = "CANCEL",
								tone = "primary",
								onConfirm = function() fn(sk) end,
							})
						end
					end,
				}) :: any,
			}
			else nil,
	}
end

export type EquipItem = {
	id: string,
	slot: string, -- "WEAPON" | "ARMOR" | "RELIC"
	name: string,
	atkBonus: number,
	defBonus: number,
	desc: string,
}

export type EquipSectionProps = {
	equipped: { [string]: string }, -- slot -> item id
	catalog: { EquipItem },
	confirm: Confirm.ConfirmFlow,
	onEquip: ((EquipItem) -> ())?,
}

local function EquipSection(props: EquipSectionProps)
	local theme = ui.useTheme()
	local selId, setSelId = React.useState(if #props.catalog > 0 then props.catalog[1].id else "")
	local selected: EquipItem? = nil

	local function findName(itemId: string?): string
		if itemId == nil then
			return "NONE"
		end
		for i = 1, #props.catalog do
			if props.catalog[i].id == itemId then
				return props.catalog[i].name
			end
		end
		return "NONE"
	end

	local listItems: { kit.MenuListItem } = {}
	for i = 1, #props.catalog do
		local g = props.catalog[i]
		if g.id == selId then
			selected = g
		end
		local isEq = props.equipped[g.slot] == g.id
		table.insert(listItems, {
			id = g.id,
			label = g.slot .. ": " .. g.name,
			badge = if isEq then "EQ" else ("+" .. tostring(g.atkBonus) .. "/" .. tostring(g.defBonus)),
			tag = "equip_item_" .. g.id,
		})
	end
	if selected == nil and #props.catalog > 0 then
		selected = props.catalog[1]
	end

	local alreadyEquipped = selected ~= nil and props.equipped[selected.slot] == selected.id

	return ui.Column {
		hMode = "fit",
		align = "stretch",
		gap = 5,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,

		ui.Label {
			text = "EQUIPMENT LOADOUT",
			scale = theme.fontScale.md,
			fg = theme.colors.accent,
		},

		ui.Panel {
			hMode = "fit",
			dir = "column",
			align = "stretch",
			gap = 2,
			pad = 5,
			bg = theme.colors.surface,
			border = theme.colors.border,
			React.createElement(kit.KeyValueRow, { label = "WEAPON", value = findName(props.equipped["WEAPON"]), valueTone = "accent", h = 15 }) :: any,
			React.createElement(kit.KeyValueRow, { label = "ARMOR", value = findName(props.equipped["ARMOR"]), valueTone = "success", h = 15 }) :: any,
			React.createElement(kit.KeyValueRow, { label = "RELIC", value = findName(props.equipped["RELIC"]), valueTone = "warning", h = 15 }) :: any,
		},

		React.createElement(kit.MenuList, {
			tag = "equip_list",
			items = listItems,
			selectedId = if selected ~= nil then selected.id else nil,
			itemHeight = 20,
			gap = 3,
			onSelect = function(id: string) setSelId(id) end,
		}) :: any,

		if selected ~= nil
			then React.createElement(kit.Button, {
				tag = "equip_apply_btn",
				label = if alreadyEquipped then "CURRENTLY EQUIPPED" else ("EQUIP " .. selected.name),
				variant = "primary",
				disabled = alreadyEquipped or props.onEquip == nil,
				h = 24,
				onClick = function()
					local g = selected :: EquipItem
					local fn = props.onEquip
					if fn ~= nil then
						props.confirm.ask({
							title = "CONFIRM EQUIP",
							message = "EQUIP " .. g.name .. " IN " .. g.slot .. "?",
							detail = "ATK +" .. tostring(g.atkBonus) .. "  DEF +" .. tostring(g.defBonus),
							confirmLabel = "OK",
							cancelLabel = "CANCEL",
							tone = "primary",
							onConfirm = function() fn(g) end,
						})
					end
				end,
			}) :: any
			else nil,
	}
end

export type SaveSlotView = {
	slot: string,
	title: string,
	exists: boolean,
	summary: string,
}

export type SaveSectionProps = {
	slots: { SaveSlotView },
	confirm: Confirm.ConfirmFlow,
	onSaveSlot: ((string) -> ())?,
	onLoadSlot: ((string) -> ())?,
	onDeleteSlot: ((string) -> ())?,
}

local function SaveSection(props: SaveSectionProps)
	local theme = ui.useTheme()
	local selSlot, setSelSlot = React.useState(if #props.slots > 0 then props.slots[1].slot else "slot_1")
	local selected: SaveSlotView? = nil
	local listItems: { kit.MenuListItem } = {}
	for i = 1, #props.slots do
		local sl = props.slots[i]
		if sl.slot == selSlot then
			selected = sl
		end
		table.insert(listItems, {
			id = sl.slot,
			label = sl.title,
			badge = if sl.exists then "SAVED" else "EMPTY",
			tag = "save_slot_" .. sl.slot,
		})
	end
	if selected == nil and #props.slots > 0 then
		selected = props.slots[1]
	end

	return ui.Column {
		hMode = "fit",
		align = "stretch",
		gap = 6,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,

		ui.Label {
			text = "SAVE & LOAD CHECKPOINTS (SAGEBIN1)",
			scale = theme.fontScale.md,
			fg = theme.colors.accent,
		},

		React.createElement(kit.MenuList, {
			tag = "save_slot_list",
			items = listItems,
			selectedId = if selected ~= nil then selected.slot else nil,
			itemHeight = 24,
			gap = 4,
			onSelect = function(id: string) setSelSlot(id) end,
		}) :: any,

		if selected ~= nil
			then ui.Panel {
				tag = "save_slot_detail",
				hMode = "fit",
				dir = "column",
				align = "stretch",
				gap = 6,
				pad = 6,
				bg = theme.colors.surface,
				border = theme.colors.border,
				ui.Label {
					text = selected.summary,
					scale = theme.fontScale.sm,
					fg = if selected.exists then theme.colors.success else theme.colors.textMuted,
				},
				ui.Row {
					h = 26,
					gap = 6,
					align = "center",
					bg = theme.colors.transparent,
					border = theme.colors.transparent,
					React.createElement(kit.Button, {
						tag = "save_write_btn",
						label = "SAVE",
						variant = "primary",
						disabled = props.onSaveSlot == nil,
						grow = 1,
						h = 24,
						onClick = function()
							local sl = selected :: SaveSlotView
							local fn = props.onSaveSlot
							if fn ~= nil then
								props.confirm.ask({
									title = "CONFIRM SAVE",
									message = (if sl.exists then "OVERWRITE " else "SAVE TO ") .. sl.title .. "?",
									detail = "WRITES SAGEBIN1 CHECKPOINT + PROGRESS.",
									confirmLabel = "OK",
									cancelLabel = "CANCEL",
									tone = "primary",
									onConfirm = function() fn(sl.slot) end,
								})
							end
						end,
					}) :: any,
					React.createElement(kit.Button, {
						tag = "save_load_btn",
						label = "LOAD",
						variant = "secondary",
						disabled = not selected.exists or props.onLoadSlot == nil,
						grow = 1,
						h = 24,
						onClick = function()
							local sl = selected :: SaveSlotView
							local fn = props.onLoadSlot
							if fn ~= nil then
								props.confirm.ask({
									title = "CONFIRM LOAD",
									message = "LOAD " .. sl.title .. "?",
									detail = "RESTORES SAVED SCENE & CHECKPOINT.",
									confirmLabel = "OK",
									cancelLabel = "CANCEL",
									tone = "primary",
									onConfirm = function() fn(sl.slot) end,
								})
							end
						end,
					}) :: any,
					React.createElement(kit.Button, {
						tag = "save_delete_btn",
						label = "DEL",
						variant = "danger",
						disabled = not selected.exists or props.onDeleteSlot == nil,
						w = 58,
						h = 24,
						onClick = function()
							local sl = selected :: SaveSlotView
							local fn = props.onDeleteSlot
							if fn ~= nil then
								props.confirm.ask({
									title = "CONFIRM DELETE",
									message = "ERASE " .. sl.title .. "?",
									detail = "CANNOT BE UNDONE.",
									confirmLabel = "OK",
									cancelLabel = "CANCEL",
									tone = "danger",
									onConfirm = function() fn(sl.slot) end,
								})
							end
						end,
					}) :: any,
				},
			}
			else nil,
	}
end

export type ExitSectionProps = {
	confirm: Confirm.ConfirmFlow,
	onReturnTitle: (() -> ())?,
	onQuitGame: (() -> ())?,
}

local function ExitSection(props: ExitSectionProps)
	local theme = ui.useTheme()
	return ui.Column {
		hMode = "fit",
		align = "stretch",
		gap = 8,
		bg = theme.colors.transparent,
		border = theme.colors.transparent,

		ui.Label {
			text = "EXIT SESSION",
			scale = theme.fontScale.md,
			fg = theme.colors.accent,
		},
		ui.Label {
			text = "CHOOSE AN EXIT OPTION (CONFIRMED VIA OK / CANCEL).",
			scale = theme.fontScale.sm,
			fg = theme.colors.textMuted,
		},
		if props.onReturnTitle ~= nil
			then React.createElement(kit.Button, {
				tag = "sys_exit_title_btn",
				label = "RETURN TO MAIN MENU",
				variant = "secondary",
				h = 28,
				onClick = function()
					local fn = props.onReturnTitle
					if fn ~= nil then
						props.confirm.ask({
							title = "RETURN TO MAIN MENU",
							message = "RETURN TO THE TITLE SCREEN?",
							detail = "UNSAVED PROGRESS WILL BE LOST.",
							confirmLabel = "OK",
							cancelLabel = "CANCEL",
							tone = "danger",
							onConfirm = fn,
						})
					end
				end,
			}) :: any
			else nil,
		if props.onQuitGame ~= nil
			then React.createElement(kit.Button, {
				tag = "sys_exit_quit_btn",
				label = "QUIT GAME TO DESKTOP",
				variant = "danger",
				h = 28,
				onClick = function()
					local fn = props.onQuitGame
					if fn ~= nil then
						props.confirm.ask({
							title = "CONFIRM EXIT",
							message = "QUIT GAME TO DESKTOP?",
							detail = "UNSAVED PROGRESS WILL BE LOST.",
							confirmLabel = "OK",
							cancelLabel = "CANCEL",
							tone = "danger",
							onConfirm = fn,
						})
					end
				end,
			}) :: any
			else nil,
	}
end

return {
	SystemMenuShell = SystemMenuShell,
	PartySection = PartySection,
	InventorySection = InventorySection,
	SkillsSection = SkillsSection,
	EquipSection = EquipSection,
	SaveSection = SaveSection,
	ExitSection = ExitSection,
}
