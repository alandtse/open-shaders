#include "UnifiedWater.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "State.h"
#include "UnifiedWater/LoadWatchdog.h"
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/MathUtils.h"
#include "Utils/VersionedRelocation.h"

#define I18N_KEY_PREFIX "feature.unified_water."

#include "RE/B/BSAtomic.h"
#include "RE/L/LoadingMenu.h"
#include "RE/M/MapMenu.h"
#include "RE/P/PlayerCharacter.h"

#include <imgui_internal.h>

namespace
{
	bool WriteHashFile(const std::filesystem::path& path, uint64_t hash);
	UnifiedWater::PostSetupGeometryObserver postSetupGeometryObserver{};
	constexpr auto kTileName = "CS_UnifiedWater_Tile";

	bool IsInteriorCellActive()
	{
		const auto tes = globals::game::tes;
		if (tes && tes->interiorCell)
			return true;

		// TES::interiorCell can lag behind during load transitions
		const auto player = globals::game::player;
		const auto cell = player ? player->GetParentCell() : nullptr;
		return cell && cell->IsInteriorCell();
	}

	/** @brief Logs the resource error alongside whether the process can see the loose file; the path stays relative so USVFS-virtualised files resolve. */
	void LogMeshLoadFailure(RE::BSResource::ErrorCode error, const char* dataRelativePath)
	{
		std::error_code ec;
		logger::error("[Unified Water] {} load failed: {}, loose file present: {}", dataRelativePath, magic_enum::enum_name(error),
			std::filesystem::exists(std::filesystem::path("Data") / dataRelativePath, ec));
	}

	bool IsShortBranch(const std::uint8_t opcode)
	{
		return opcode == 0xEB || (opcode >= 0x70 && opcode <= 0x7F);
	}

	bool IsNearConditionalBranch(const std::uint8_t first, const std::uint8_t second)
	{
		return first == 0x0F && second >= 0x80 && second <= 0x8F;
	}

	void PatchBranchToUnconditional(const std::uintptr_t address, const char* label)
	{
		const auto bytes = reinterpret_cast<const std::uint8_t*>(address);

		// Match the branch width in the loaded executable before patching
		if (IsShortBranch(bytes[0])) {
			REL::safe_write(address, &REL::JMP8, 1);
			logger::debug("[Unified Water] Patched short branch for {} at {:X}", label, address);
			return;
		}

		if (IsNearConditionalBranch(bytes[0], bytes[1])) {
			// Preserve the existing rel32 target when replacing a near conditional jump
			constexpr std::uint8_t patch[2] = { REL::NOP, REL::JMP32 };
			REL::safe_write(address, patch, sizeof(patch));
			logger::debug("[Unified Water] Patched near branch for {} at {:X}", label, address);
			return;
		}

		logger::error("[Unified Water] Skipping {} patch at {:X}: unexpected branch bytes {:02X} {:02X}", label, address, bytes[0], bytes[1]);
	}

	bool CanPatchBranch(const std::uintptr_t address)
	{
		const auto bytes = reinterpret_cast<const std::uint8_t*>(address);
		return IsShortBranch(bytes[0]) || IsNearConditionalBranch(bytes[0], bytes[1]);
	}

	/** @brief Disables the vanilla LOD water and flow map paths that Unified Water supersedes. Irreversible, so it must only run once water resources are validated. */
	bool DisableVanillaWaterLOD()
	{
		// DataLoaded can run more than once, and re-patching a patched branch no longer matches either encoding
		static bool patched = false;
		if (patched)
			return true;

		// Skip iterating attached meshes and calling TESWaterSystem::AddLODWater, this is handled in Attach now
		const auto attachedMeshAddLoop = REL::RelocationID(30934, 31737).address() + REL::Relocate(0x109, 0x109);
		const auto lodWaterAddLoop = REL::RelocationID(30978, 31751).address() + REL::Relocate(0x54, 0xEA);

		if (!CanPatchBranch(attachedMeshAddLoop) || !CanPatchBranch(lodWaterAddLoop)) {
			logger::error("[Unified Water] Unexpected branch bytes at {:X} or {:X}; another mod may patch the same code", attachedMeshAddLoop, lodWaterAddLoop);
			return false;
		}
		patched = true;

		PatchBranchToUnconditional(attachedMeshAddLoop, "attached mesh add loop");
		PatchBranchToUnconditional(lodWaterAddLoop, "LOD water add loop");

		// Patch out the compute shader calls that write to the flow map in Main::RenderWaterEffects
		REL::safe_fill(REL::RelocationID(35561, 36560).address() + REL::Relocate(0x1B7, 0x1F7), REL::NOP, 5);
		REL::safe_fill(REL::RelocationID(35561, 36560).address() + REL::Relocate(0x1EA, 0x22A), REL::NOP, 5);
		REL::safe_fill(REL::RelocationID(35561, 36560).address() + REL::Relocate(0x202, 0x242), REL::NOP, 5);
		return true;
	}

	/** @brief Hands @p object to the engine's deferred release queue, which destroys it at a safe point once the caller's references drop. */
	void QueueDeferredRelease(RE::NiPointer<RE::NiRefObject>& object)
	{
		RE::QueueNiRefObjectForDeferredRelease(object);
	}

	/** @brief Erases the entry at @p it, queueing it for deferred release as the engine's own array erase does. */
	template <class Entry>
	void EraseEntry(RE::BSTArray<RE::NiPointer<Entry>>& entries, typename RE::BSTArray<RE::NiPointer<Entry>>::iterator it)
	{
		RE::NiPointer<RE::NiRefObject> released{ it->get() };
		QueueDeferredRelease(released);
		entries.erase(it);
	}

	/**
	 * @brief Removes @p entry from @p entries when the array holds its last reference, as TESWaterSystem::RemoveWater does.
	 * @param firstNew Size of @p entries before the tile's AddWater; entries from this index on were created by it and are always removed.
	 */
	template <class Entry>
	void RemoveOrphanedEntry(RE::BSTArray<RE::NiPointer<Entry>>& entries, const Entry* entry, std::uint32_t firstNew)
	{
		if (!entry)
			return;
		const auto it = std::ranges::find_if(entries, [&](const auto& candidate) { return candidate.get() == entry; });
		if (it == entries.end())
			return;
		// A tile-created entry points at the tile's material, so a transient reference from another thread must not keep it listed past the tile
		if (static_cast<std::uint32_t>(it - entries.begin()) < firstNew && entry->GetRefCount() != 1)
			return;
		EraseEntry(entries, it);
	}

	void ShowAllSegments(RE::BSSubIndexTriShape* shape)
	{
		static REL::Relocation<decltype(&ShowAllSegments)> func{ RELOCATION_ID(75026, 76788) };
		func(shape);
	}

	RE::TESWaterForm* GetOriginalLODWaterForm(const RE::TESWorldSpace* worldSpace)
	{
		constexpr RE::FormID kDefaultWaterFormID = 0x18;
		if (worldSpace->flags.any(RE::TESWorldSpace::Flag::kNoLODWater))
			return nullptr;
		return worldSpace->lodWater ? worldSpace->lodWater : RE::TESForm::LookupByID<RE::TESWaterForm>(kDefaultWaterFormID);
	}

	/** @brief Whether the original water in @p waterNode can fill cells that @p tiles leave dry in a mod's worldspace, whose plugin can lack cells that its distant terrain has. */
	bool HasModWorldGap(const RE::TESWorldSpace* worldSpace, const std::vector<WaterCache::Instruction>& tiles, const RE::NiNode& waterNode)
	{
		const auto plugin = worldSpace->GetFile(0);
		if (!plugin || WaterCacheBuild::IsBaseGameWorld(plugin->GetFilename()) || !GetOriginalLODWaterForm(worldSpace))
			return false;

		std::uint32_t tileCells = 0;
		for (const auto& tile : tiles) {
			if (tile.form.ptr)
				tileCells += tile.size * tile.size;
		}

		std::uint32_t originalTriangles = 0;
		for (const auto& child : waterNode.GetChildren()) {
			if (const auto shape = child ? child->AsTriShape() : nullptr; shape && shape->name != kTileName)
				originalTriangles += shape->GetTrishapeRuntimeData().triangleCount;
		}
		return !WaterCacheBuild::CoversOriginalWater(tileCells, originalTriangles);
	}

	/** @brief The BSWaterShaderProperty on @p geometry, or nullptr when it has another shader property. */
	RE::BSWaterShaderProperty* GetWaterShaderProperty(const RE::BSGeometry* geometry)
	{
		const auto prop = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
		return prop && prop->GetRTTI() == globals::rtti::BSWaterShaderPropertyRTTI.get() ? static_cast<RE::BSWaterShaderProperty*>(prop) : nullptr;
	}

	/** @brief The water material of @p object's shape, or nullptr. */
	RE::BSWaterShaderMaterial* GetWaterMaterial(const RE::TESWaterObject* object)
	{
		const auto prop = object ? GetWaterShaderProperty(object->shape.get()) : nullptr;
		return prop ? static_cast<RE::BSWaterShaderMaterial*>(prop->GetBaseMaterial()) : nullptr;
	}

	/**
	 * @brief Makes every entry's waterMaterial a material a water in waterObjects still owns, or evicts the entry when none does.
	 * Entries keep a raw pointer to the creating water's material, and RemoveWater and the per-frame prune release that water without updating it.
	 * The caller must hold TESWaterSystem::lock; the stored pointer is only compared, never dereferenced.
	 */
	template <class Entry>
	void RepairSharedMaterials(const RE::TESWaterSystem* waterSystem, RE::BSTArray<RE::NiPointer<Entry>>& entries, RE::NiPointer<Entry> RE::TESWaterObject::* member)
	{
		for (auto index = entries.size(); index-- > 0;) {
			const auto entry = entries[index].get();
			if (!entry)
				continue;
			RE::BSWaterShaderMaterial* replacement = nullptr;
			bool current = false;
			for (const auto& object : waterSystem->waterObjects) {
				if (!object || (object.get()->*member).get() != entry)
					continue;
				const auto material = GetWaterMaterial(object.get());
				if (!material)
					continue;
				if (material == entry->waterMaterial) {
					current = true;
					break;
				}
				if (!replacement)
					replacement = material;
			}
			if (current)
				continue;
			// A null waterMaterial faults in AddWater, so an entry with no live material is dropped
			if (replacement)
				entry->waterMaterial = replacement;
			else
				EraseEntry(entries, entries.begin() + index);
		}
	}
}

void UnifiedWater::TESWaterSystem_AddWater::thunk(RE::TESWaterSystem* waterSystem, RE::NiAVObject* water, RE::TESWaterForm* waterType, float waterHeight, const RE::BSTArray<RE::NiPointer<RE::BSMultiBoundAABB>>* multiBounds, bool noDisplacement, bool isProcedural)
{
	RE::BSSpinLockGuard guard(waterSystem->lock);
	RepairSharedMaterials(waterSystem, waterSystem->waterReflections, &RE::TESWaterObject::reflections);
	RepairSharedMaterials(waterSystem, waterSystem->waterNormals, &RE::TESWaterObject::normals);
	func(waterSystem, water, waterType, waterHeight, multiBounds, noDisplacement, isProcedural);
}

json UnifiedWater::GetDiagnostics()
{
	return { { "waterDataReady", IsWaterDataReady() } };
}

void UnifiedWater::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section || !IsWaterDataReady())
		return;

	if (Util::Button(T(TKEY("regenerate_flowmap"), "Regenerate Flowmap"))) {
		RE::NiPointer<RE::NiSourceTexture> texture;
		if (flowmap.RegenerateAndLoadFlowmap(loadOrderHash) && flowmap.TryGetFlowmap(texture))
			SetFlowmapTex(texture);
	}

	if (Util::Button(T(TKEY("regenerate_caches"), "Regenerate Caches")))
		waterCache.RegenerateCaches();
}

void UnifiedWater::DrawOverlay()
{
	if (!waterCache.IsBuildRunning() && !waterCache.HasBuildFailed())
		return;

	const float scale = Util::GetUIScale();
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * scale;
	const auto& style = ImGui::GetStyle();

	// Stack below shader compilation window if it's visible this frame
	float vOffset = 0.0f;
	if (auto* shaderWin = ImGui::FindWindowByName("ShaderCompilationInfo")) {
		if (shaderWin->Active) {
			vOffset = (shaderWin->Pos.y + shaderWin->Size.y) - pos + style.ItemSpacing.y;
		}
	}
	// Also stack below shader blocking overlay if visible
	if (auto* blockingWin = ImGui::FindWindowByName("ShaderBlockingInfo")) {
		if (blockingWin->Active) {
			float blockingBottom = (blockingWin->Pos.y + blockingWin->Size.y) - pos + style.ItemSpacing.y;
			if (blockingBottom > vOffset)
				vOffset = blockingBottom;
		}
	}

	const auto snapshot = waterCache.GetBuildProgressSnapshot();

	auto& themeSettings = Menu::GetSingleton()->GetTheme();

	if (waterCache.IsBuildRunning()) {
		auto progressTitle = T(TKEY("generating_water_cache"), "Generating Water Cache:");
		auto percent = snapshot.total ? static_cast<float>(snapshot.completed) / static_cast<float>(snapshot.total) : 0.0f;
		auto progressOverlay = fmt::format("{}/{} ({:2.1f}%)", snapshot.completed, snapshot.total, 100 * percent);

		ImGui::SetNextWindowPos(ImVec2(pos, pos + vOffset));
		if (!ImGui::Begin("UWCacheCreationInfo", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
			ImGui::End();
			return;
		}
		ImGui::TextUnformatted(progressTitle);
		ImGui::ProgressBar(percent, ImVec2(0.0f, 0.0f), progressOverlay.c_str());

		ImGui::End();
	} else if (waterCache.HasBuildFailed()) {
		ImGui::SetNextWindowPos(ImVec2(pos, pos + vOffset));
		if (!ImGui::Begin("UWCacheCreationInfo", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
			ImGui::End();
			return;
		}

		ImGui::TextColored(themeSettings.StatusPalette.Error, T("feature.unified_water.error_water_cache_generation_failed_for_worldspaces_check", "ERROR: Water cache generation failed for %d WorldSpaces. Check installation and OpenShaders.log"), snapshot.failed);

		ImGui::End();
	}
}

bool UnifiedWater::IsOverlayVisible() const
{
	return true;
}

void UnifiedWater::DataLoaded()
{
	if (IsWaterDataReady())
		return;

	auto args = RE::BSModelDB::DBTraits::ArgsType();
	args.unk8 = false;
	args.unkA = false;
	args.postProcess = false;
	RE::NiPointer<RE::NiNode> nif;

	const auto fail = [this](std::string reason) {
		logger::error("[Unified Water] {}; distant water falls back to vanilla LOD", reason);
		failedLoadedMessage = std::move(reason);
	};

	if (const auto error = RE::BSModelDB::Demand("meshes\\water\\watermesh.nif", nif, args); error != RE::BSResource::ErrorCode::kNone) {
		LogMeshLoadFailure(error, "meshes\\water\\WaterMesh.nif");
		fail("Failed to load water mesh");
		return;
	}
	auto* root = nif && !nif->GetChildren().empty() ? nif->GetChildren().front().get() : nullptr;
	auto* node = root ? root->AsNode() : nullptr;
	const auto shape = node && !node->GetChildren().empty() ? node->GetChildren().front() : nullptr;
	if (!shape || !shape->AsTriShape()) {
		fail("Invalid water mesh hierarchy");
		return;
	}

	const LoadWatchdog watchdog;
	const bool changed = LoadOrderChanged(loadOrderHash);
	if (!loadOrderHash || !gFlowMapSourceTex || !gFlowMapSize || !gDisplacementMeshFlowCellOffset || !gDisplacementCellTexCoordOffset || !gDisplacementMeshPos) {
		fail("Water globals unavailable");
		return;
	}
	const bool flowmapLoaded = changed ? flowmap.RegenerateAndLoadFlowmap(loadOrderHash) : flowmap.LoadOrGenerateFlowmap(loadOrderHash);
	if (!flowmapLoaded) {
		fail("Water flowmap unavailable");
		return;
	}

	const bool started = changed ? waterCache.RegenerateCaches() : waterCache.LoadOrGenerateCaches();
	waterCache.WaitForBuild();
	if (!started || waterCache.HasBuildFailed()) {
		fail("Water cache unavailable");
		return;
	}

	RE::NiPointer<RE::NiSourceTexture> texture;
	if (!flowmap.TryGetFlowmap(texture)) {
		fail("Flowmap texture unavailable");
		return;
	}
	if (!DisableVanillaWaterLOD()) {
		fail("Could not disable vanilla water LOD");
		return;
	}

	waterMesh = RE::NiPointer(shape->AsTriShape());
	SetFlowmapTex(texture);
	failedLoadedMessage.clear();
	waterDataReady.store(true, std::memory_order_release);
	if (changed)
		WriteHashFile(Util::PathHelpers::GetCommunityShaderPath() / "UWLoadOrder.hash", loadOrderHash);

	if (!MenuOpenCloseEventHandler::Register()) {
		logger::warn("[Unified Water] MenuOpenCloseEventHandler registration failed");
	}
}

RE::BSEventNotifyControl UnifiedWater::MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	if (!event)
		return RE::BSEventNotifyControl::kContinue;

	auto& singleton = globals::features::unifiedWater;

	if (event->menuName == RE::LoadingMenu::MENU_NAME && !event->opening) {
		// Some interiors keep exterior state alive until after the load screen closes
		singleton.UpdateWaterLODCull();
	} else if (event->menuName == RE::MapMenu::MENU_NAME) {
		// The world map renders exterior LOD even while the player is in an interior
		singleton.mapMenuOpen.store(event->opening, std::memory_order_release);
		singleton.UpdateWaterLODCull();
	}

	return RE::BSEventNotifyControl::kContinue;
}

bool UnifiedWater::MenuOpenCloseEventHandler::Register()
{
	static MenuOpenCloseEventHandler singleton;
	static bool registered = false;

	// DataLoaded can run more than once on some reload paths
	if (registered)
		return true;

	const auto ui = globals::game::ui;
	if (!ui) {
		logger::error("[Unified Water] UI event source not found");
		return false;
	}

	const auto source = ui->GetEventSource<RE::MenuOpenCloseEvent>();
	if (!source) {
		logger::error("[Unified Water] MenuOpenCloseEvent source not found");
		return false;
	}

	source->AddEventSink(&singleton);
	registered = true;
	logger::debug("[Unified Water] Registered MenuOpenCloseEventHandler");
	return true;
}

namespace
{
	// Permissive sharing so a lingering handle on UWLoadOrder.hash never blocks a
	// later attempt with ERROR_SHARING_VIOLATION -- reproduced directly: writes
	// failed while SkyrimVR.exe was still running, succeeded once it exited.
	// The retry only helps a transient locker (AV/indexer), not a persistent one.
	constexpr int kShareRetries = 3;
	constexpr DWORD kShareRetryDelayMs = 50;

	/** Raise when the same plugins and plugin version must produce different cached tiles. */
	constexpr std::uint32_t kCacheRevision = 1;

	bool ReadHashFile(const std::filesystem::path& path, uint64_t& outHash)
	{
		for (int attempt = 0; attempt < kShareRetries; ++attempt) {
			winrt::file_handle handle{ CreateFileW(path.c_str(), GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
				OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr) };
			if (handle) {
				DWORD bytesRead = 0;
				const bool ok = ReadFile(handle.get(), &outHash, sizeof(outHash), &bytesRead, nullptr) &&
				                bytesRead == sizeof(outHash);
				if (!ok)
					logger::warn("[Unified Water] '{}' exists but could not be fully read; treating as no persisted hash", Util::PathHelpers::ToUtf8(path));
				return ok;
			}
			const DWORD err = GetLastError();
			if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
				return false;
			if ((err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) && attempt + 1 < kShareRetries) {
				Sleep(kShareRetryDelayMs);
				continue;
			}
			logger::warn("[Unified Water] Failed to open '{}' for reading (error {})", Util::PathHelpers::ToUtf8(path), err);
			return false;
		}
		return false;
	}

	bool WriteHashFile(const std::filesystem::path& path, uint64_t hash)
	{
		for (int attempt = 0; attempt < kShareRetries; ++attempt) {
			winrt::file_handle handle{ CreateFileW(path.c_str(), GENERIC_WRITE,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
				CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr) };
			if (handle) {
				DWORD bytesWritten = 0;
				const bool ok = WriteFile(handle.get(), &hash, sizeof(hash), &bytesWritten, nullptr) &&
				                bytesWritten == sizeof(hash);
				if (!ok)
					logger::error("[Unified Water] Failed to persist load-order hash to '{}'; cache will regenerate again next launch", Util::PathHelpers::ToUtf8(path));
				return ok;
			}
			const DWORD err = GetLastError();
			if ((err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) && attempt + 1 < kShareRetries) {
				Sleep(kShareRetryDelayMs);
				continue;
			}
			logger::error("[Unified Water] Failed to open '{}' for writing (error {}); cache will regenerate again next launch", Util::PathHelpers::ToUtf8(path), err);
			return false;
		}
		return false;
	}
}

bool UnifiedWater::LoadOrderChanged(uint64_t& hash)
{
	auto* dataHandler = RE::TESDataHandler::GetSingleton();
	if (!dataHandler)
		return false;

	hash = Util::kFnv1a64Basis;

	auto addToHash = [&](const RE::TESFile* file) {
		if (!file || file->fileName[0] == '\0')
			return;
		hash = Util::Fnv1a64(file->fileName, hash);
	};

	if (const auto mods = dataHandler->GetLoadedMods()) {
		const uint32_t count = dataHandler->GetLoadedModCount();
		for (uint32_t i = 0, n = count; i < n; ++i)
			addToHash(mods[i]);
		// The last regular plugin turned light shifts the form IDs in the caches, but not this list of names
		Util::AppendFnv1a64LittleEndian(hash, count);
	}

	if (const auto lightMods = dataHandler->GetLoadedLightMods()) {
		const uint32_t count = dataHandler->GetLoadedLightModCount();
		for (uint32_t i = 0, n = count; i < n; ++i)
			addToHash(lightMods[i]);
	}

	// An updated plugin and terrain LOD built anew keep every name, but not the cells or the grid the tiles were cached from
	for (const auto* worldSpace : WaterCache::GetValidWorldSpaces()) {
		const auto grid = WaterCache::GetTerrainGrid(worldSpace);
		Util::AppendFnv1a64LittleEndian(hash, static_cast<uint32_t>(grid.originX));
		Util::AppendFnv1a64LittleEndian(hash, static_cast<uint32_t>(grid.originY));

		const auto* files = worldSpace->sourceFiles.array;
		if (!files)
			continue;
		for (const auto* file : *files) {
			if (!file)
				continue;
			Util::AppendFnv1a64LittleEndian(hash, file->fileData.fileSizeLo);
			Util::AppendFnv1a64LittleEndian(hash, static_cast<uint64_t>(file->fileData.lastWriteTime));
		}
	}

	hash = Util::Fnv1a64(Plugin::VERSION.string(), hash);
	Util::AppendFnv1a64LittleEndian(hash, kCacheRevision);

	// Data/ root is subject to a persistent external lock while the game runs (reproduced:
	// writes fail with ERROR_SHARING_VIOLATION for the whole session, unrelated to our own
	// handles). Our plugin's own subfolder isn't -- SettingsUser.json writes there every
	// session without issue -- so the hash lives there instead of directly under Data/.
	const std::filesystem::path path = Util::PathHelpers::GetCommunityShaderPath() / "UWLoadOrder.hash";

	uint64_t existingHash = 0;
	ReadHashFile(path, existingHash);

	const bool changed = hash != existingHash;
	logger::debug("[Unified Water] Load order hash: computed={:#x} persisted={:#x} changed={}", hash, existingHash, changed);

	return changed;
}

void UnifiedWater::SetFlowmapTex(const RE::NiPointer<RE::NiSourceTexture>& tex) const
{
	*gFlowMapSourceTex = tex;
	*gFlowMapSize = flowmap.GetWidth();

	logger::debug("[Unified Water] [Flowmap] Texture set");
}

void UnifiedWater::PostPostLoad()
{
	stl::detour_thunk<TES_SetWorldSpace>(REL::RelocationID(13170, 13315));
	stl::detour_thunk<TES_DestroySkyCell>(REL::RelocationID(20029, 20463));

	stl::write_thunk_call<TESWaterSystem_InitializeWater_SetWaterShaderMaterialParams>(REL::RelocationID(31388, 32179).address() + REL::Relocate(0x360, 0x3BC, 0x35B));
	stl::write_vfunc<0x4, BSWaterShaderMaterial_ComputeCRC32>(RE::VTABLE_BSWaterShaderMaterial[0]);

	stl::detour_thunk<BGSTerrainChunk_Attach>(REL::RelocationID(30934, 31737));

	stl::detour_thunk<BGSTerrainChunk_Detach>(REL::RelocationID(30936, 31739));

	stl::detour_thunk<TESWaterSystem_AddWater>(REL::RelocationID(31388, 32179));

	stl::detour_thunk<BGSTerrainNode_UpdateWaterMeshSubVisibility>(Util::VersionedRelocation::ResolveID(31059, 31846, 523588));

	stl::detour_thunk<TESWaterSystem_UpdateDisplacementMeshPosition>(REL::RelocationID(31384, 32175));

	InstallSetupGeometryHook();

	gWaterLOD = &RE::BGSTerrainManager::GetWaterNode();
	// Water SetupGeometry reads the grids-to-load copy as ObjectUV.x, so writing the flow-map size here feeds the shader.
	gFlowMapSize = &RE::TES::GetGridsToLoadCopy();
	gFlowMapSourceTex = &RE::BSShaderManager::GetWaterFlowMapSourceTexture();
	gDisplacementCellTexCoordOffset = reinterpret_cast<float4*>(&RE::BSShaderManager::GetWaterDisplacementCellTexCoordOffset());
	gDisplacementMeshPos = &RE::BSShaderManager::GetWaterDisplacementMeshPosition();
	gDisplacementMeshFlowCellOffset = &RE::BSShaderManager::GetWaterDisplacementMeshFlowCellOffset();

	logger::debug("[Unified Water] Installed hooks");
}

namespace
{
	// Vanilla material CRC omits normal texture names and wind, so distinct water forms can collide and
	// steal each other's Normals01/02/03 or scroll. Fold both into CRC via this side channel —
	// never stash them in normalTexture1 (that used to null the pointer and kill BLEND_NORMALS scroll).
	// Keyed to the material the hash was computed for, so an unrelated ComputeCRC32 call for a
	// different material on the same thread can't consume it.
	thread_local uint32_t t_waterNormalTextureHash = 0;
	thread_local const RE::BSWaterShaderMaterial* t_pendingHashMaterial = nullptr;
}

void UnifiedWater::TESWaterSystem_InitializeWater_SetWaterShaderMaterialParams::thunk(RE::TESWaterForm* form, RE::BSWaterShaderMaterial* material)
{
	t_pendingHashMaterial = nullptr;

	func(form, material);

	uint32_t hash = Util::kFnv1a32Basis;
	auto addStrToHash = [&](const char* str) {
		hash = Util::Fnv1a32(str, hash);
	};

	addStrToHash(form->noiseTextures[0].textureName.c_str());
	addStrToHash(form->noiseTextures[1].textureName.c_str());
	addStrToHash(form->noiseTextures[2].textureName.c_str());
	addStrToHash(form->noiseTextures[3].textureName.c_str());
	auto addWindToHash = [&](const float (&wind)[3]) {
		hash = Util::Fnv1a32({ reinterpret_cast<const char*>(wind), sizeof(wind) }, hash);
	};
	addWindToHash(form->data.noiseWindDirectionA);
	addWindToHash(form->data.noiseWindSpeedA);
	t_waterNormalTextureHash = hash;
	t_pendingHashMaterial = material;
}

int32_t UnifiedWater::BSWaterShaderMaterial_ComputeCRC32::thunk(RE::BSWaterShaderMaterial* material, uint32_t srcHash)
{
	if (t_pendingHashMaterial == material) {
		srcHash ^= t_waterNormalTextureHash + (srcHash << 6) + (srcHash >> 2);
		t_pendingHashMaterial = nullptr;
	}
	return func(material, srcHash);
}

bool UnifiedWater::IsWaterDataReady() const
{
	return waterDataReady.load(std::memory_order_acquire);
}

bool UnifiedWater::IsExteriorWorldspaceActive() const
{
	// Interior cells may still inherit stale exterior worldspace state during transitions
	return exteriorWorldspaceActive.load(std::memory_order_acquire) && !IsInteriorCellActive();
}

void UnifiedWater::UpdateWaterLODCull() const
{
	if (!IsWaterDataReady())
		return;

	// Only hide UW's generated LOD root, preserving child tile cull flags
	if (gWaterLOD && *gWaterLOD) {
		const bool cull = !IsExteriorWorldspaceActive() && !mapMenuOpen.load(std::memory_order_acquire);
		if ((*gWaterLOD)->GetAppCulled() != cull) {
			(*gWaterLOD)->SetAppCulled(cull);
		}
	}
}

void UnifiedWater::TES_SetWorldSpace::thunk(RE::TES* tes, RE::TESWorldSpace* worldSpace, bool isExterior)
{
	func(tes, worldSpace, isExterior);

	auto& singleton = globals::features::unifiedWater;
	singleton.exteriorWorldspaceActive.store(worldSpace && isExterior, std::memory_order_release);
	if (singleton.IsWaterDataReady())
		singleton.waterCache.SetCurrentWorldSpace(worldSpace);
	singleton.UpdateWaterLODCull();
}

void UnifiedWater::TES_DestroySkyCell::thunk(RE::TES* tes)
{
	func(tes);

	auto& singleton = globals::features::unifiedWater;
	singleton.exteriorWorldspaceActive.store(false, std::memory_order_release);
	if (singleton.IsWaterDataReady())
		singleton.waterCache.SetCurrentWorldSpace(nullptr);
	singleton.UpdateWaterLODCull();
}

void UnifiedWater::BGSTerrainNode_UpdateWaterMeshSubVisibility::thunk(const RE::BGSTerrainNode* node, RE::BSMultiBoundNode* waterParent)
{
	if (!globals::features::unifiedWater.IsWaterDataReady()) {
		func(node, waterParent);
		return;
	}

	if (!node || !waterParent)
		return;

	if (node->GetLODLevel() != 4)
		return;

	const auto tes = globals::game::tes;
	if (!tes || !tes->gridCells)
		return;

	const auto& gridCells = tes->gridCells;

	const int32_t offsetX = tes->currentGridX - static_cast<int32_t>(gridCells->length >> 1);
	const int32_t offsetY = tes->currentGridY - static_cast<int32_t>(gridCells->length >> 1);
	const int32_t length = static_cast<int32_t>(gridCells->length);

	for (const auto& child : waterParent->GetChildren()) {
		if (!child)
			continue;

		const bool hidesLoadedCellsBySegment = child->AsSubIndexTriShape() != nullptr;
		if (hidesLoadedCellsBySegment) {
			func(node, waterParent);
			return;
		}

		int32_t x, y;
		Util::WorldToCell(child->world.translate, x, y);

		x -= offsetX;
		y -= offsetY;

		bool cull = false;
		if (x >= 0 && y >= 0 && x < length && y < length) {
			RE::TESObjectCELL* cell = nullptr;
			if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
				// Skyrim 1.7 added a shared lock around the terrain-cell map lookup. Keep
				// the guard scoped to the lookup, matching the native function.
				static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
				const RE::BSReadLockGuard lock(*terrainCellMapLock);
				cell = gridCells->GetCell(x, y);
			} else {
				cell = gridCells->GetCell(x, y);
			}

			if (cell && cell->cellState.any(RE::TESObjectCELL::CellState::kAttached, static_cast<RE::TESObjectCELL::CellState>(6))) {
				// Keep LOD visible when a loaded dry cell has no active water to replace it
				cull = cell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater);
			}
		}

		child->SetAppCulled(cull);
	}
}

void UnifiedWater::BGSTerrainChunk_Attach::thunk(RE::BGSTerrainChunk* block)
{
	const auto waterSystem = RE::TESWaterSystem::GetSingleton();
	auto& singleton = globals::features::unifiedWater;

	std::vector<std::pair<RE::BSTriShape*, const WaterCache::Instruction*>> built;
	bool attaching = false;
	RE::NiPointer<RE::BSMultiBoundNode> water;
	// Keeps the backing RuntimeCache alive for as long as `built` holds pointers into it.
	WaterCache::InstructionResult instructionResult;
	WaterCache::Instruction originalWater;

	if (singleton.IsWaterDataReady() && block && block->doneLoading && !block->attached && block->chunk && block->waterNode) {
		// Keep terrain water alive while moving it out of its owning node
		water = block->waterNode;
		block->chunk->DetachChild2(water.get());
		water->local.translate = block->chunk->local.translate;

		RE::NiUpdateData updateData;
		water->UpdateUpwardPass(updateData);

		const auto node = block->terrainNode;
		const auto lodLevel = node->GetLODLevel();
		const auto worldSpace = block->terrainNode->manager->worldSpace;

		instructionResult = singleton.waterCache.GetInstructions(worldSpace, lodLevel, node->baseCellX, node->baseCellY);
		const auto instructions = instructionResult.instructions;
		if (!instructions)
			logger::debug("[Unified Water] No instructions found for {} chunk at {}, {}", worldSpace->GetFormEditorID(), node->baseCellX, node->baseCellY);

		const bool hasInstruction = instructions && std::ranges::any_of(*instructions, [](const auto& instruction) { return instruction.form.ptr != nullptr; });
		if (hasInstruction && !HasModWorldGap(worldSpace, *instructions, *water)) {
			// Detach by index because DetachChild mutates the child list
			auto count = water->GetChildren().size();
			while (count > 0) {
				const auto child = water->GetChildren()[count - 1];
				if (child) {
					waterSystem->RemoveWater(child.get());
				}
				water->DetachChildAt(--count);
			}

			// The game's LOD files mark this node kAllPass, which draws every tile under it as soon as the block's own box is in view
			water->GetRuntimeData().cullingMode = RE::BSCullingProcess::BSCPCullingType::kNormal;

			for (auto& instruction : *instructions) {
				if (!instruction.form.ptr)
					continue;

				RE::NiCloningProcess cloningProcess;

				RE::BSTriShape* shape = singleton.waterMesh->CreateClone(cloningProcess)->AsTriShape();

				const auto posX = (instruction.x - node->baseCellX) * 4096.0f + instruction.size * 2048.0f;
				const auto posY = (instruction.y - node->baseCellY) * 4096.0f + instruction.size * 2048.0f;
				shape->local.scale = static_cast<float>(instruction.size);
				shape->local.translate = { posX, posY, instruction.waterHeight };
				shape->name = kTileName;

				water->AttachChild(shape, true);
				built.emplace_back(shape, &instruction);

				block->waterAttached = true;
			}
		} else if (originalWater.form.ptr = GetOriginalLODWaterForm(worldSpace); originalWater.form.ptr) {
			originalWater.waterHeight = worldSpace->lodWaterHeight;
			for (const auto& child : water->GetChildren()) {
				const auto shape = child ? child->AsTriShape() : nullptr;
				if (!shape)
					continue;
				built.emplace_back(shape, &originalWater);
				block->waterAttached = true;
			}
		}

		if (built.empty()) {
			block->chunk->AttachChild(water.get(), true);
		} else {
			attaching = true;
		}
	}

	func(block);

	if (!attaching || !block->waterAttached) {
		singleton.UpdateWaterLODCull();
		return;
	}

	// Reserve up front so AddWater can't reallocate waterObjects mid-loop and free a buffer other threads may be iterating.
	{
		RE::BSSpinLockGuard guard(waterSystem->lock);
		waterSystem->waterObjects.reserve(waterSystem->waterObjects.size() + static_cast<std::uint32_t>(built.size()));
	}

	for (auto& [shape, instruction] : built) {
		const bool isTile = instruction != &originalWater;
		if (!isTile) {
			if (const auto segmented = shape->AsSubIndexTriShape())
				ShowAllSegments(segmented);
			// AddWater sets up reflections only with this flag, which the tile mesh always has but original water may lack
			if (const auto waterShaderProp = GetWaterShaderProperty(shape))
				waterShaderProp->waterFlags = RE::BSWaterShaderProperty::WaterFlag::kUseReflections;
		}

		{
			// Held across AddWater so no other thread can reuse this tile's reflection or normals, which keep raw pointers to its material
			RE::BSSpinLockGuard guard(waterSystem->lock);
			// Evicting inside AddWater would shift the entry indices recorded below
			RepairSharedMaterials(waterSystem, waterSystem->waterReflections, &RE::TESWaterObject::reflections);
			RepairSharedMaterials(waterSystem, waterSystem->waterNormals, &RE::TESWaterObject::normals);
			const auto firstNewReflection = waterSystem->waterReflections.size();
			const auto firstNewNormals = waterSystem->waterNormals.size();
			waterSystem->AddWater(shape, instruction->form.ptr, instruction->waterHeight, nullptr, true, false);

			// Remove from WaterSystem, will manage it ourselves
			if (!waterSystem->waterObjects.empty() && waterSystem->waterObjects.back()->shape.get() == shape) {
				const auto reflections = waterSystem->waterObjects.back()->reflections.get();
				const auto normals = waterSystem->waterObjects.back()->normals.get();
				waterSystem->waterObjects.pop_back();
				RemoveOrphanedEntry(waterSystem->waterReflections, reflections, firstNewReflection);
				RemoveOrphanedEntry(waterSystem->waterNormals, normals, firstNewNormals);
			}
		}

		if (const auto waterShaderProp = GetWaterShaderProperty(shape)) {
			REX::EnumSet waterFlags = RE::BSWaterShaderProperty::WaterFlag::kDepth;
			waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kRefractions;
			waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kUseCubemapReflections;
			waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kUseReflections;
			const bool hasFlowmapCoordinates = isTile;
			if (hasFlowmapCoordinates && instruction->form.ptr->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap))
				waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kEnableFlowmap;
			if (hasFlowmapCoordinates && instruction->form.ptr->flags.any(RE::TESWaterForm::Flag::kBlendNormals))
				waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kBlendNormals;
			waterShaderProp->waterFlags = waterFlags;
		}
	}

	if (auto waterLOD = singleton.gWaterLOD; waterLOD && *waterLOD) {
		(*waterLOD)->AttachChild(water.get(), true);
		singleton.UpdateWaterLODCull();
	} else if (block->chunk) {
		// If the LOD root is unavailable, keep ownership on the chunk
		block->chunk->AttachChild(water.get(), true);
		block->waterAttached = false;
	} else {
		block->waterNode = nullptr;
		block->waterAttached = false;
	}
	waterSystem->Enable();
}

void UnifiedWater::BGSTerrainChunk_Detach::thunk(RE::BGSTerrainChunk* block)
{
	if (!block) {
		return;
	}
	if (!globals::features::unifiedWater.IsWaterDataReady()) {
		func(block);
		return;
	}

	RE::NiPointer<RE::BSMultiBoundNode> water(block->waterNode);
	const bool wasWaterAttached = water && block->waterAttached;

	// Hide UW-managed water from vanilla detach so it does not delete it
	if (wasWaterAttached)
		block->waterNode = nullptr;

	func(block);

	if (wasWaterAttached) {
		// Drop generated child tiles before parking the reusable water node
		auto count = water->GetChildren().size();
		while (count > 0) {
			const auto& child = water->GetChildren()[--count];
			if (child && child->name == kTileName)
				water->DetachChildAt(count);
		}

		if (auto waterLOD = globals::features::unifiedWater.gWaterLOD; waterLOD && *waterLOD)
			(*waterLOD)->DetachChild(water.get());

		// Park water under the detached chunk so block->waterNode stays valid
		if (block->chunk) {
			block->chunk->AttachChild(water.get(), true);
			block->waterNode = water;
		} else {
			block->waterNode = nullptr;
		}

		block->waterAttached = false;
		globals::features::unifiedWater.UpdateWaterLODCull();
	}
}

void UnifiedWater::BSWaterShader_SetupGeometry::thunk(RE::BSShader* waterShader, RE::BSRenderPass* pass, uint32_t renderFlags)
{
	auto& singleton = globals::features::unifiedWater;

	// Both water stages read WaterFlowmapAtlas to choose atlas or vanilla UVs and fog. Only draws whose ObjectUV and
	// CellTexCoordOffset are rewritten below set it, so interior water keeps vanilla UVs while the atlas is loaded.
	constexpr auto atlas = static_cast<uint32_t>(State::ExtraShaderDescriptors::WaterFlowmapAtlas);
	auto& descriptor = globals::state->permutationData.ExtraShaderDescriptor;
	descriptor &= ~atlas;
	if (singleton.IsWaterDataReady() && singleton.IsExteriorWorldspaceActive() && pass && pass->geometry) {
		descriptor |= atlas;

		// ObjectUV.xyz below, xy contains width and height, z contains mesh scale
		// Previously flowmap size was in x, yz contained flowmap offset for water displacement mesh
		*singleton.gFlowMapSize = singleton.flowmap.GetWidth();                                            // ObjectUV.x
		singleton.gDisplacementMeshFlowCellOffset->x = static_cast<float>(singleton.flowmap.GetHeight());  // ObjectUV.y
		singleton.gDisplacementMeshFlowCellOffset->y = 1.0f - pass->geometry->local.scale;                 // ObjectUV.z (counters 1 - x in SetupGeometry)

		if (const auto waterShaderProp = GetWaterShaderProperty(pass->geometry)) {
			int32_t x, y;
			Util::WorldToCell(pass->geometry->world.translate, x, y);
			// CellTexCoordOffset.xyzw below - applies to non-displacement water only
			// xy is world cell flowmap based (0,0 is corner of flow map), zw is world cell
			// Funky maths here to counter what's being done in SetupGeometry
			// Previously these values were relative to the 5x5 flow grid centered on the player
			waterShaderProp->flowX = x + singleton.flowmap.GetOffsetX();                                                                 // CellTexCoordOffset.x
			waterShaderProp->flowY = y + singleton.flowmap.GetOffsetY() + singleton.flowmap.GetWidth() - singleton.flowmap.GetHeight();  // CellTexCoordOffset.y
			waterShaderProp->cellX = x;                                                                                                  // CellTexCoordOffset.z
			waterShaderProp->cellY = y;                                                                                                  // CellTexCoordOffset.w
		}
	}

	func(waterShader, pass, renderFlags);
	if (postSetupGeometryObserver)
		postSetupGeometryObserver();
}

void UnifiedWater::InstallSetupGeometryHook()
{
	static bool installed = false;
	if (installed)
		return;
	stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);
	installed = true;
}

void UnifiedWater::SetPostSetupGeometryObserver(PostSetupGeometryObserver a_observer) noexcept
{
	postSetupGeometryObserver = a_observer;
}

void UnifiedWater::TESWaterSystem_UpdateDisplacementMeshPosition::thunk(RE::TESWaterSystem* waterSystem)
{
	func(waterSystem);

	const auto& singleton = globals::features::unifiedWater;
	singleton.UpdateWaterLODCull();

	if (!singleton.IsWaterDataReady() || !singleton.IsExteriorWorldspaceActive())
		return;

	const float posX = singleton.gDisplacementMeshPos->x / 4096.0f;
	const float posY = singleton.gDisplacementMeshPos->y / 4096.0f;
	const float offsetX = static_cast<float>(singleton.flowmap.GetOffsetX());
	const float offsetY = static_cast<float>(singleton.flowmap.GetOffsetY());
	const float height = static_cast<float>(singleton.flowmap.GetHeight());

	// CellTexCoordOffset.xyzw below - applies to displacement water only
	// Previously the values were calculated relative to the 5x5 flow grid
	*singleton.gDisplacementCellTexCoordOffset = float4(posX + offsetX, height - (posY + offsetY), posX, 1 - posY);
}
#undef I18N_KEY_PREFIX
