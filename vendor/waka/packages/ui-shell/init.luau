--!strict
-- SPDX-License-Identifier: Apache-2.0
-- waka/ui-shell: First-party Game Shell framework (Main Menu, Pause Screen,
-- RPG System Menu with PARTY/INVENTORY/SKILLS/EQUIP/SAVE/EXIT, and OK/Cancel confirm).

local Confirm = require("./confirm")
local MainMenu = require("./main_menu")
local PauseMenu = require("./pause_menu")
local SystemMenu = require("./system_menu")

export type ConfirmRequest = Confirm.ConfirmRequest
export type ConfirmFlow = Confirm.ConfirmFlow
export type ConfirmOverlayProps = Confirm.ConfirmOverlayProps

export type LevelEntry = MainMenu.LevelEntry
export type MainMenuAction = MainMenu.MainMenuAction
export type MainMenuProps = MainMenu.MainMenuProps

export type PauseExtraAction = PauseMenu.PauseExtraAction
export type PauseMenuProps = PauseMenu.PauseMenuProps

export type SystemMenuSection = SystemMenu.SystemMenuSection
export type SystemMenuProps = SystemMenu.SystemMenuProps
export type PartyMember = SystemMenu.PartyMember
export type PartySectionProps = SystemMenu.PartySectionProps
export type InventoryItem = SystemMenu.InventoryItem
export type InventorySectionProps = SystemMenu.InventorySectionProps
export type SkillEntry = SystemMenu.SkillEntry
export type SkillsSectionProps = SystemMenu.SkillsSectionProps
export type EquipItem = SystemMenu.EquipItem
export type EquipSectionProps = SystemMenu.EquipSectionProps
export type SaveSlotView = SystemMenu.SaveSlotView
export type SaveSectionProps = SystemMenu.SaveSectionProps
export type ExitSectionProps = SystemMenu.ExitSectionProps

return {
	useConfirmFlow = Confirm.useConfirmFlow,
	ConfirmOverlay = Confirm.ConfirmOverlay,
	MainMenuScreen = MainMenu.MainMenuScreen,
	PauseMenuModal = PauseMenu.PauseMenuModal,
	SystemMenuShell = SystemMenu.SystemMenuShell,
	PartySection = SystemMenu.PartySection,
	InventorySection = SystemMenu.InventorySection,
	SkillsSection = SystemMenu.SkillsSection,
	EquipSection = SystemMenu.EquipSection,
	SaveSection = SystemMenu.SaveSection,
	ExitSection = SystemMenu.ExitSection,
}
