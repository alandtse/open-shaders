#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "OverlayPanel.h"

struct Setting;
class Effect;

namespace Overlays
{
	struct RowInfo;
}

namespace UITree
{
	struct ViewOptions;
}

/** @brief Standalone ENB-style editor for Effects 11 presets. */
class Effects11Editor
{
public:
	/** @brief Returns the shared preset editor. */
	static Effects11Editor& GetSingleton();

	/** @brief Opens the editor and closes the Open Shaders menu. */
	void Open(bool a_returnToMenu);

	/** @brief Closes the editor. */
	void Close(bool a_restoreMenu = true);

	/** @brief Hotkey entry point: opens the editor (returning to the menu if it was open), or closes it. */
	void Toggle();

	/** @brief Reports whether the preset editor is visible. */
	bool IsOpen() const { return open.load(std::memory_order_relaxed); }

	/** @brief Draws the editor windows. Called once per frame by the overlay renderer while open. */
	void Draw();

	/** @brief Draws the status summary and "Open editor" launcher on the Effects 11 feature page. */
	void DrawLauncher();

	/** @brief True if ESC should close the editor (no popup or text field consumed it). */
	bool ShouldHandleEscapeKey();

	/** @brief Loads the preset at this location, asking first when the current one has unsaved changes. */
	void RequestPresetSwitch(const std::filesystem::path& a_root);

	/** @brief Clears the unsaved mark and puts the reload mark back to what the files need; every route that writes the preset or reads it from disk calls it. */
	void OnPresetSynced()
	{
		dirty = false;
		shaderReloadNeeded = savedReloadNeeded;
	}

	/** @brief Notes whether the preset's files hold a compile-time option its shaders were not compiled with; every save calls it. */
	void OnPresetWritten() { savedReloadNeeded = shaderReloadNeeded; }

	/** @brief Clears the reload mark; called whenever the preset's shaders are compiled anew. */
	void OnShadersReloaded() { shaderReloadNeeded = savedReloadNeeded = false; }

	/** @brief Moves both panels back to their default positions on the next frame. */
	void RequestLayoutReset() { resetLayout = true; }

private:
	Effects11Editor() = default;

	/** Time-of-day focus: which period values are shown. 0-7 select a single TimeOfDayValue index. */
	static constexpr int kFocusCurrent = -2;
	static constexpr int kFocusAll = -1;

	enum class PendingAction
	{
		None,
		Revert,
		ReloadShaders,
		SwitchPreset
	};

	// Windows
	void DrawSettingsWindow();
	void DrawShaderWindow();
	void DrawNoPreset();
	void DrawOverlayWindow();

	// Settings window parts
	void DrawToolbar();
	void DrawStatus();
	void DrawSearchBar(std::string& a_filter, const char* a_hint, bool& a_focusRequest);
	void DrawPeriodFocusCombo();
	void DrawSections();
	std::vector<const Setting*> CollectRows(const std::string& a_category, const char* a_name) const;
	void DrawCategory(const std::string& a_category, const char* a_name, const char* a_description, const std::vector<const Setting*>& a_rows);
	void DrawCategoryWeatherToggle(const std::string& a_category);
	void DrawParticleOwnershipToggle();
	void DrawWeatherFileList();
	void DrawSettingRow(const Setting& a_setting, bool a_categoryActive);
	void DrawTimeOfDayRows(const Setting& a_setting, const char* a_label, bool a_editable, bool& a_labelHovered);
	void DrawColorTimeOfDayRow(const Setting& a_setting, const char* a_label, bool a_editable, bool& a_labelHovered);
	void DrawSettingTooltip(const Setting& a_setting, const std::string& a_name, bool a_dependencyMet, const Overlays::RowInfo* a_overlayRow);

	// Shader window parts
	void DrawEffectSection(Effect& a_effect, uint32_t a_enableSettingID, const char* a_friendlyName, UITree::ViewOptions& a_totals);
	int CountHiddenPeriodParameters() const;

	// Actions
	bool HasUnsavedChanges() const;
	/** @brief Re-resolves the active preset's paths and which part of its layout is missing. */
	void RefreshPresetPaths();
	/** @brief Saves the preset and its overlays. @return False when nothing was loaded or an overlay write failed; unsaved changes stay marked. */
	bool Save();
	void Revert();
	void ReloadShaders();
	void SwitchPreset();
	void RequestAction(PendingAction a_action);
	void RunAction(PendingAction a_action);
	void DrawPendingActionPopup();
	void HandleShortcuts(bool& a_focusSearch);

	// Time of day
	float PeriodWeight(int a_period) const;
	bool IsPeriodActive(int a_period) const;
	bool IsPeriodFocused(int a_period) const;
	bool IsEffectPeriodShown(const std::string& a_period) const;
	std::vector<int> FocusedPeriods(bool a_exteriorOnly) const;
	std::string ActivePeriodSummary(bool a_withWeights) const;
	bool IsInterior() const;

	/** @brief File that edits to this category's weather-aware settings are written to. */
	std::string EditTargetFile(const std::string& a_category) const;
	/** @brief Weather whose values SettingManager edits: the one that dominates the current blend. */
	uint32_t EditWeatherID() const;

	std::atomic<bool> open{ false };
	bool returnToMenu = false;
	bool showShaderPanel = true;
	bool showOverlayPanel = false;
	OverlayPanel overlayPanel;
	bool resetLayout = false;
	bool dirty = false;
	bool shaderReloadNeeded = false;
	bool savedReloadNeeded = false;  // what the files on disk need
	bool suppressNextEscape = false;
	bool popupOpenLastFrame = false;
	bool focusSettingsSearch = false;
	bool focusShaderSearch = false;
	int periodFocus = kFocusCurrent;
	int hiddenPeriodParameters = 0;
	PendingAction pendingAction = PendingAction::None;
	bool pendingSaveFailed = false;
	std::filesystem::path requestedPresetRoot;
	std::string settingsFilter;
	std::string shaderFilter;

	/** Preset file locations, cached because resolving them touches the disk. */
	struct PresetPaths
	{
		/** The first piece of a preset layout that is absent, in lookup order. */
		enum class Missing
		{
			IniFile,
			SeriesFolder,
			MainEffect
		};

		std::string iniFull;
		std::string iniDisplay;
		Missing missing = Missing::MainEffect;
		std::string missingPath;
	} presetPaths;
};
