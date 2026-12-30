#pragma once

#include <d3d11.h>
#include <filesystem>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <winrt/base.h>

#include "PackManifest.h"
#include "PostProcessingMode.h"
#include "PresetActivation.h"
#include "PresetCompatibility.h"
#include "PresetContent.h"
#include "PresetProvider.h"
#include "Utils/UI.h"

struct Feature;

/** @brief Discovers unified preset packs (Effects 11 and CS Presets payloads) plus orphan Effects 11 presets. */
class UnifiedPresetCatalog
{
public:
	/** @brief Where a pack was found: a Presets pack folder, a standalone Effects 11 preset, or the game root / Data install. */
	enum class SourceKind
	{
		UnifiedPack,
		Effects11Orphan,
		Effects11Legacy,
		LegacyBaseline,
		LegacyScene
	};

	/** @brief Pipeline a pack targets, declared by the manifest's "type" field. */
	enum class PresetType
	{
		CS,
		E11,
		Baseline
	};

	static constexpr const char* kPresetTypeKey = "type";
	/** @brief Manifest object of feature short names → disabled-at-boot (same shape as Settings "Disable at Boot"). */
	static constexpr const char* kDisableAtBootKey = "disableAtBoot";
	/** @brief Manifest object of feature short names → handed from Effects 11 back to CS scene settings (E11Handoff). */
	static constexpr const char* kSceneControlKey = "sceneControl";
	/** @brief Folder inside a pack holding baseline feature overwrites, one `<FeatureShortName>.json` per feature. */
	static constexpr const char* kBaselineSubdir = "Baseline";

	/** @brief The manifest spelling of a preset type. */
	static const char* GetPresetTypeName(PresetType type);

	/** @brief A discovered pack's manifest data, backend payloads and lazily loaded artwork. */
	struct PackInfo : PackManifest
	{
		std::string id;
		/// csVersion, requiredFeatures and requiredPlugins checked against this session, refreshed by each Discover.
		PresetCompatibility::Warning compat;

		bool hasEffects11 = false;
		bool hasCSPresets = false;
		bool hasBaseline = false;
		bool hasScenePipelineSettings = false;
		bool hasBaselinePipelineSettings = false;
		bool hasFormEdits = false;  ///< Ships CS Editor form edits under Forms/; applied as CS content.
		/// Feature short names the pack's Baseline folder sets, sorted; empty without a baseline payload.
		std::vector<std::string> baselineFeatures;
		/// Feature short names → disabled at boot when this baseline pack is enabled (manifest disableAtBoot).
		std::unordered_map<std::string, bool> disableAtBoot;
		/// Declared type; groups the pack, while the has* payload flags still decide what Apply loads.
		std::optional<PresetType> type;
		bool valid = true;
		std::string invalidReason;

		SourceKind source = SourceKind::UnifiedPack;
		std::filesystem::path rootPath;  ///< Pack folder or library root
		std::vector<std::filesystem::path> legacySceneFiles;
		std::filesystem::path effects11Root;  ///< Folder with enbseries.ini + enbseries/
		PresetProvider* provider = nullptr;

		std::filesystem::path logoPath;
		std::filesystem::path coverPath;
		std::vector<std::filesystem::path> screenshotPaths;

		winrt::com_ptr<ID3D11ShaderResourceView> logoSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> coverSRV;
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> screenshotSRVs;
		bool artworkLoaded = false;

		/** @brief Grouped as E11: the declared type, else whether an Effects 11 payload was found. */
		bool IsE11() const { return type ? *type == PresetType::E11 : hasEffects11; }
		/** @brief Grouped as CS: the declared type, else whether scene files or form edits were found. */
		bool IsCS() const { return type ? *type == PresetType::CS : hasCSPresets || hasFormEdits; }
		/** @brief Grouped as Baseline: the declared type, else whether a Baseline folder was found. */
		bool IsBaseline() const { return type ? *type == PresetType::Baseline : hasBaseline; }
		/** @brief Grouped under the given type. */
		bool IsType(PresetType presetType) const
		{
			switch (presetType) {
			case PresetType::E11:
				return IsE11();
			case PresetType::Baseline:
				return IsBaseline();
			default:
				return IsCS();
			}
		}
		/** @brief Ships an Effects 11, scene or form payload, not only Base Settings. */
		bool HasReplaceablePayload() const { return hasEffects11 || hasCSPresets || hasFormEdits; }
		/** @brief Ships settings or records the load order can layer, unlike a plain Effects 11 preset. */
		bool HasLayers() const { return hasBaseline || hasCSPresets || hasFormEdits; }
		/** @brief A declared Baseline pack without Effects 11: its scene layer never carries Post Processing settings. */
		bool IsPipelineNeutral() const { return type && *type == PresetType::Baseline && !hasEffects11; }
		/** @brief Whether a CS or E11 export may write into the pack: false when it is grouped only under the other one. */
		bool AcceptsExport(PresetType exportType) const
		{
			// Base settings fit any pack: CS and E11 presets carry a Baseline folder of their own.
			if (exportType == PresetType::Baseline)
				return true;
			const auto otherType = exportType == PresetType::E11 ? PresetType::CS : PresetType::E11;
			return IsType(exportType) || !IsType(otherType);
		}
		/** @brief Whether a Baseline export may merge scene settings or form edits into the pack; a CS or E11 pack keeps its own. */
		bool AcceptsBaselineLayers() const { return IsPipelineNeutral() || (!type && !HasReplaceablePayload()); }
	};

	static UnifiedPresetCatalog& GetSingleton();
	/** @brief Discovers optional preset adapters through the canonical feature registry. */
	static std::vector<PresetProvider*> GetProviders();
	/** @brief Returns the adapter that can currently hand this feature to the preset settings layer, or null. */
	static PresetProvider* FindHandoffProvider(std::string_view featureShortName);
	/** @brief Returns the payload adapter for a manifest type, when installed. */
	static PresetProvider* GetPayloadProvider(PresetType type);
	/** @brief Returns the selected backend identifier, including an empty legacy identifier. */
	std::optional<std::string> GetActivePayloadPresetId(const PresetProvider& provider) const;
	/** @brief Returns the revision used to invalidate derived preset state. */
	std::uint64_t GetRevision() const { return revision; }
	/** @brief Updates local user customizations without changing shared preset payloads. */
	void SetBaseSettingsCustomizations(const nlohmann::json& state);
	/** @brief Persists preset choices and affected local settings together. */
	bool SaveActiveState() const;
	/** @brief Restores a supplied personal configuration without reading or writing disk. */
	void LoadActiveState(const nlohmann::json& settings);

	/** @brief Rescans every pack and orphan, sorted by name, releasing loaded artwork and reloading the active id. */
	void Discover(bool allowAutomaticActivation = true);
	/** @brief Rescans and reapplies selected payloads, optionally admitting new presets.
	 *  @param yieldingPackId Without automatic activation, this pack is turned off if it conflicts with another enabled one. */
	bool Refresh(bool allowAutomaticActivation = true, bool reloadFormEdits = true, const std::string& yieldingPackId = {});
	/** @brief Packs from the last Discover. */
	const std::vector<PackInfo>& GetPacks() const { return packs; }

	/** @brief The applied pack's id, empty when none. */
	const std::string& GetActivePackId() const { return activePackId; }
	/** @brief The id of every enabled scene pack, in load order (a later pack wins). */
	const std::vector<std::string>& GetEnabledScenePackIds() const { return enabledScenePackIds; }
	/** @brief Sets and persists the active pack id. */
	void SetActivePackId(const std::string& id);

	/** @brief The pipeline the last applied or disabled pack chose, if any. */
	std::optional<PostProcessingMode::Mode> GetActivePipeline() const { return activePipeline; }
	/** @brief Bumped each time a pack chooses the pipeline. The user config records the revision it was
	 *  saved against, so a pack applied after the last save decides the pipeline at the next start. */
	uint32_t GetPipelineRevision() const { return pipelineRevision; }

	/** @brief Folder of the active unified pack; empty when none is active or the active preset is an orphan. */
	std::filesystem::path GetActivePackRoot() const;
	/** @brief Roots of every enabled scene pack, highest priority first: scene and form lookups keep the first match. */
	std::vector<std::filesystem::path> GetActivePackRoots() const;
	/** @brief Returns enabled record-bearing roots, highest priority first. */
	std::vector<std::filesystem::path> GetActiveFormPackRoots() const;

	/** @brief Whether the scene payload of a pack is enabled. */
	bool IsScenePackEnabled(const std::string& id) const;
	/** @brief Roots of one installed pack, retaining VFS precedence. */
	std::vector<std::filesystem::path> GetPackRoots(const std::string& id) const;
	/** @brief Whether this file is selected and primary within its supplying pack. */
	bool IsSceneFileEnabled(const std::filesystem::path& path) const;
	/** @brief Whether installed presets apply automatically, layered by the load order. */
	bool GetAutomaticPresets() const;
	/** @brief Persists the automatic-preset preference. */
	bool SetAutomaticPresets(bool enabled);
	/** @brief Orders legacy scene files, which share one folder, by the priority of the enabled packs that own them. */
	void SortLegacySceneFiles(std::vector<std::filesystem::path>& files) const;
	/** @brief Enabled scene packs that set an address this pack sets differently, highest priority first. Leaves out
	 *  packs that applying this one would replace. */
	std::vector<std::string> GetConflictingPacks(const std::string& id) const;
	/** @brief Enabled scene packs that applying this one turns off, because they need another pipeline or payload. */
	std::vector<std::string> GetReplacedPacks(const std::string& id) const;
	/** @brief Whether a pack's values win over an enabled pack's: by load order, or because applying it puts it on top. */
	bool WinsOver(const std::string& id, const std::string& otherId) const;
	/** @brief Readable names of the scene settings and forms two packs set differently, cached until the next Discover. */
	const std::vector<std::string>& GetConflictingSettings(const std::string& id, const std::string& otherId) const;

	/** @brief Resolves a UTF-8 settings path against the game directory first, then the active pack's roots, then the
	 *  other enabled scene packs' roots, highest priority first.
	 *  @return The first existing candidate, or the path unchanged when none exists. */
	std::filesystem::path ResolveActivePackPath(std::string_view utf8Path) const;

	/** @brief The pack with this id, or null. */
	PackInfo* FindPack(const std::string& id);
	const PackInfo* FindPack(const std::string& id) const;
	/** @brief The id of the pack an export under this name writes to: the sanitized name, in the spelling of the
	 *  installed pack it matches, since Windows folder names ignore case. */
	std::string GetExportPackId(const std::string& name) const;
	/** @brief Ids of the installed packs, enabled or not, that set a value rather than a deletion at an address of a
	 *  scene document.
	 *  @param relative The document's path inside a pack, which gives its scene context. */
	std::vector<std::string> GetPacksSettingValue(const std::filesystem::path& relative, const nlohmann::json& document) const;

	/** @brief Matching pack indices in load order, highest priority first. */
	std::vector<size_t> Query(std::optional<PresetType> typeFilter, const std::string& search) const;

	/** @brief Loads a pack's logo, cover and screenshots once; the cover stands in for a missing logo. */
	bool EnsureArtwork(PackInfo& pack);
	/** @brief Drops every pack's artwork textures. */
	void ReleaseAllArtwork();

	/** @brief Applies Effects11, enables this pack's scene and form payload, and enables its Baseline overwrites. A pack
	 *  that needs another pipeline or payload replaces the enabled one, the rest stack. The pack goes to the top of the
	 *  load order, except that one with only Base Settings keeps its saved place. */
	bool ApplyPack(const std::string& id, bool saveEffects11Current = true, bool reloadFormEdits = false);

	/** @brief Turns the active pack off: an Effects 11 pack switches the pipeline to Vanilla,
	 *  and the scene layer and form edits fall back to the user's own. */
	bool DisableActivePack();
	/** @brief Disables a selected pack's scene, form, pipeline and Base Settings layers together. */
	bool DisablePack(const std::string& id);
	/** @brief Atomically edits one preset value and reapplies enabled layers, rolling back on failure. */
	PresetContent::SettingEditResult EditPackSetting(const std::string& id, const std::filesystem::path& relative,
		const std::string& path, const nlohmann::json& expected, const nlohmann::json& value);
	/** @brief Atomically edits grouped preset values and restores every source file on failure. */
	PresetContent::SettingEditResult EditPackSettings(std::span<const PresetContent::SettingEdit> edits);
	/** @brief Deletes selected settings or one exact backing file, restoring it if reapplication fails. */
	bool DeletePackSettings(const std::string& id, const std::filesystem::path& relative, std::span<const std::string> paths, bool entireFile);
	/** @brief Deletes settings across files as one rollback-capable preset transaction. */
	bool DeletePackSettings(const std::string& id, const PresetContent::Selection& selection);
	/** @brief Keeps a pack made in game off, across restarts too, until the user applies it. */
	void RequireManualApply(const std::string& id);
	/** @brief Toasts the packs a newly installed one turned off at startup; call once ImGui is initialised. */
	void ShowStartupConflicts() const;
	/** @brief Whether a pack has its own deletable library folder. */
	bool CanDeletePack(const std::string& id) const;
	/** @brief Disables a pack and moves its folder to the library's hidden deleted-presets folder. */
	bool DeletePack(const std::string& id);

	/** @brief Every installed pack's id, lowest priority first: a later pack wins any setting it shares with an earlier one.
	 *  Disabled packs are included, so enabling one again restores its place. */
	const std::vector<std::string>& GetLoadOrder() const { return loadOrder; }
	/** @brief Ids of packs whose Baseline overwrites are enabled, in load order (a later pack wins). */
	const std::vector<std::string>& GetBaselinePackIds() const { return baselinePackIds; }
	/** @brief Whether a pack's Baseline overwrites are enabled. */
	bool IsBaselineEnabled(const std::string& id) const;
	/** @brief Reloads the layers a pack that is active or has its Baseline enabled supplies, so freshly exported
	 *  files take effect. The pipeline and the load order stay as they are. */
	void ReapplyIfInUse(const std::string& id);
	/** @brief Asks, once for every pack enabled since the last answer, whether Baseline packs that set settings
	 *  the user changed should replace those edits. Call every frame the menu or the CS editor is open. */
	void DrawBaselineOverlapPrompt();

	/** @brief Stops applying a pack's Baseline overwrites; its features fall back to the layers beneath,
	 *  with the user's edits kept on top.
	 *  @return False when the pack was not enabled. */
	bool RemoveBaseline(const std::string& id);

	/** @brief Moves an installed pack, enabled or not, past the next one with settings or records and reapplies enabled layers.
	 *  @param raise True moves it later, so it wins over the pack it passes; false moves it earlier.
	 *  @param baselinesOnly Moves a pack that has Base Settings past the next such pack.
	 *  @return False when the pack is absent or lacks required Base Settings, is already at that end, or the new order could not be saved. */
	bool MovePack(const std::string& id, bool raise, bool baselinesOnly = false);
	/** @brief Whether MovePack has another pack with settings or records to pass in that direction. */
	bool CanMovePack(const std::string& id, bool raise) const { return FindMoveTarget(id, raise).has_value(); }

	/** @brief Applies enabled packs' handoff defaults with the user's active pack choices on top. */
	void LoadSceneControl() const;
	/** @brief Updates a provider handoff choice, restoring it if persistence fails. */
	bool SetSceneControl(const std::string& featureShortName, bool handedOff);

	/** @brief SettingsUser.json section holding the active pack state, written whenever it changes. */
	static constexpr const char* kUserSettingsKey = "Presets";
	/** @brief The active pack state as stored under kUserSettingsKey; State::Save writes it with the rest. */
	nlohmann::json SerializeActiveState() const;

	/** @brief Writes a starter manifest for a pack folder that has none, so an exported Baseline shows up as a preset.
	 *  @return True when a manifest exists afterwards. */
	static bool EnsureBaselineManifest(const std::filesystem::path& packRoot, const std::string& displayName);
	/** @brief Refuses authoring into legacy imports without creating replacement files. */
	bool PreparePackExport(const std::string& id) const;

	/** @brief Creates the presets root if needed and opens its real path in Explorer. */
	bool OpenPresetsFolder() const;
	/** @brief Opens a pack's folder in Explorer, preferring its physical copy over the MO2 VFS path. */
	bool OpenPackFolder(const std::string& id) const;
	/** @brief Copies a pack under a new name; Discover lists it. @return The new id, or empty on failure. */
	std::string DuplicatePack(const std::string& id, const std::string& newName);

	/** @brief A pack's manifest file: `<PackId>.json`, else the legacy `preset.json` when only that exists. */
	static std::filesystem::path GetPackManifestPath(const std::filesystem::path& packRoot);

	/** @brief Parses a pack's manifest.
	 *  @param outError Receives the parse error when the manifest exists but is invalid.
	 *  @return The manifest object, or an empty object when absent or invalid. */
	static nlohmann::json ReadPackManifest(const std::filesystem::path& packRoot, std::string* outError = nullptr);

	/** @brief PackInfo::IsPipelineNeutral read from the pack's own files, for callers that can run before Discover. */
	static bool IsPipelineNeutralPack(const std::filesystem::path& packRoot);

private:
	UnifiedPresetCatalog() { LoadActiveState(); }

	/** @brief Reads the persisted active pack state from SettingsUser.json, clearing it when missing or bad. */
	void LoadActiveState();
	/** @brief The highest enabled scene pack, passing over Base Settings packs while another one is enabled. */
	std::string FindTopScenePackId() const;
	/** @brief Adds newly enabled packs to the load order and sorts both id lists by it. */
	void SyncLoadOrder();
	/** @brief The load order slot MovePack swaps a pack with, or null at that end. */
	std::optional<size_t> FindMoveTarget(const std::string& id, bool raise, bool baselinesOnly = false) const;
	/** @brief Enables a pack's Baseline overwrites at its place in the load order; the caller reapplies the layers. */
	void EnableBaseline(const PackInfo& pack);
	/** @brief Applies selection changes and persists only after every runtime layer accepts them. */
	bool ApplyChange(const std::function<bool()>& change, const std::function<bool()>& rollback = {}, bool forceFormReload = false);
	/** @brief Whether the two packs need different pipelines or payloads, so only one can be enabled. */
	bool ExcludesPack(const std::string& id, const std::string& otherId) const;
	/** @brief Removes a pack's selected layers inside an active selection transaction. */
	bool DeactivatePack(const std::string& id);
	/** @brief Records that the user turned every layer of a pack off; the caller persists. */
	void MarkDisabled(const std::string& id);
	/** @brief Adds a pack whose Baseline sets settings the user changed to the pending overlap prompt. */
	void QueueBaselineOverlap(const std::string& packId, const std::vector<Feature*>& features);

	/** @brief Adds each folder under Presets as a pack, read from its manifest. */
	void DiscoverUnifiedPacks();
	/** @brief Exposes legacy feature overwrites as read-only Base Settings packs. */
	void DiscoverLegacyBaselines();
	/** @brief Exposes loose legacy scenes without copying or rewriting their files. */
	void DiscoverLegacyScenes();
	/** @brief Rebuilds the catalog and its selection in memory. */
	void ScanInstalledPacks(bool automatic, bool startup = false, const std::string& yieldingPackId = {});
	/** @brief Reads what each scene pack sets and selects the enabled ones. */
	void DiscoverSceneActivation(bool automatic, std::span<const std::string> previousOrder, std::span<const std::string> returning);
	/** @brief Reconciles the pipeline with all enabled scene and baseline layers. */
	void UpdatePackPipeline();
	/** @brief Adds provider-owned library and legacy payloads not covered by unified packs. */
	void DiscoverProviderPresets();
	/** @brief Switches to the pipeline a pack chose, recording it as the pack layer's choice; the caller persists.
	 *  @return False, recording nothing, when the pipeline cannot run. */
	bool UsePackPipeline(PresetProvider& provider, bool active = true);

	/** @brief Decodes an image file into an SRV; false when missing or undecodable. */
	static bool LoadTextureSRV(const std::filesystem::path& path, winrt::com_ptr<ID3D11ShaderResourceView>& outSRV);

	std::vector<PackInfo> packs;
	bool startupDiscoveryPending = true;
	std::string activePackId;
	/// Every installed pack, enabled or not, lowest priority first. The two lists below say which of its layers are on, in this order.
	std::vector<std::string> loadOrder;
	std::vector<std::string> enabledScenePackIds;
	std::vector<std::string> startupConflictIds;
	/// GetConflictingSettings answers for the last Discover, by pack id pair.
	mutable std::map<std::pair<std::string, std::string>, std::vector<std::string>> conflictingSettings;
	std::vector<std::string> baselinePackIds;
	std::map<std::string, PresetActivation::Footprint> sceneFootprints;
	std::optional<PostProcessingMode::Mode> activePipeline;
	uint32_t pipelineRevision = 0;
	/// Pack id → the user's Effects 11 handoff choices for it, over the pack's own sceneControl.
	nlohmann::json sceneControlOverrides = nlohmann::json::object();
	nlohmann::json preservedState = nlohmann::json::object();
	mutable std::uint64_t revision = 0;

	/// Packs, and the feature names they overlap, waiting on the overlap prompt.
	std::vector<std::string> overlapPackIds;
	std::vector<std::string> overlapFeatureNames;
	Util::ConfirmationPopup overlapPrompt;
};
