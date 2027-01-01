#include "TerrainVariation.h"
#include "../Util.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/Fonts.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.terrain_variation."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TerrainVariation::Settings,
	enableMeshSupport)

void TerrainVariation::DrawSettings()
{
	{
		MenuFonts::FontRoleGuard bodyGuard(Menu::FontRole::Body);
		ImGui::TextWrapped("%s", T(TKEY("always_enabled_note"),
									 "Terrain Variation is always enabled when installed. To turn it off, use Disable at Boot."));
	}

	ImGui::Spacing();

	if (Util::CheckboxFlag(T(TKEY("enable_mesh_support"), "Enable Mesh Support"), settings.enableMeshSupport)) {
		logger::info("TerrainVariation mesh support setting changed to: {}", settings.enableMeshSupport != 0);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_mesh_support_tooltip"),
							  "Applies terrain variation to meshes whose diffuse texture is referenced by a landscape texture record.\nIn landscape folders, cliff faces, mountain slabs and copies whose filenames match a referenced texture also qualify.\nOther textures, characters and other skinned meshes, alpha-tested meshes, decals and materials without texture wrapping are excluded."));
	}
}

#undef I18N_KEY_PREFIX

namespace
{
	constexpr std::string_view LandscapeDirectory = "landscape/";

	std::string CanonicaliseTexturePath(std::string_view a_path)
	{
		auto canonical = Util::NormalizeTexturePath(a_path);
		canonical.erase(0, Util::kTextureFolder.size() + 1);
		return Util::ToForwardSlashes(std::move(canonical));
	}

	bool IsInLandscapeDirectory(std::string_view a_canonical)
	{
		return a_canonical.starts_with(LandscapeDirectory) || a_canonical.find("/landscape/") != std::string_view::npos;
	}

	std::string_view GetFileName(std::string_view a_canonical)
	{
		const auto separator = a_canonical.rfind('/');
		return separator == std::string_view::npos ? a_canonical : a_canonical.substr(separator + 1);
	}

	// Cliff faces and mountain slabs tile like the ground, but no land texture record paints them.
	// Cliff root cards do not tile.
	bool IsCliffOrSlab(std::string_view a_fileName)
	{
		return a_fileName.starts_with("mountainslab") ||
		       (a_fileName.find("cliff") != std::string_view::npos && a_fileName.find("root") == std::string_view::npos);
	}
}

void TerrainVariation::DataLoaded()
{
	auto dataHandler = RE::TESDataHandler::GetSingleton();
	if (dataHandler == nullptr) {
		logger::warn("TerrainVariation: No data handler, landscape texture path list unavailable; mesh support will not match any meshes");
		return;
	}

	const auto& landTextures = dataHandler->GetFormArray<RE::TESLandTexture>();

	const std::unique_lock lock(meshTextureMutex);

	landscapeDiffusePaths.clear();
	landscapeDiffuseFileNames.clear();
	ClearMeshTextureCache();

	for (auto landTexture : landTextures) {
		if (landTexture == nullptr) {
			continue;
		}

		AddLandscapeDiffusePath(landTexture->textureSet);
	}

	logger::info("TerrainVariation: Collected {} landscape diffuse texture paths ({} file names) from {} land texture records", landscapeDiffusePaths.size(), landscapeDiffuseFileNames.size(), landTextures.size());
}

void TerrainVariation::TESObjectLAND_SetupMaterial(const RE::TESObjectLAND* a_land)
{
	if (a_land == nullptr || a_land->loadedData == nullptr) {
		return;
	}

	const std::unique_lock lock(meshTextureMutex);
	bool added = false;
	const auto addSwap = [&](const RE::TESLandTexture* a_texture) {
		if (a_texture != nullptr && AddLandscapeDiffusePath(Util::GetSeasonalSwap(a_texture->textureSet))) {
			added = true;
		}
	};

	addSwap(RE::TESLandTexture::GetDefaultLandTexture());
	for (const auto* texture : a_land->loadedData->defQuadTextures) {
		addSwap(texture);
	}
	for (const auto& quadTextures : a_land->loadedData->quadTextures) {
		for (const auto* texture : quadTextures) {
			addSwap(texture);
		}
	}

	if (added) {
		ClearMeshTextureCache();
	}
}

bool TerrainVariation::AddLandscapeDiffusePath(RE::BGSTextureSet* a_textureSet)
{
	const auto path = a_textureSet ? a_textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
	if (path == nullptr || *path == '\0') {
		return false;
	}

	auto canonical = CanonicaliseTexturePath(path);
	landscapeDiffuseFileNames.emplace(GetFileName(canonical));
	return landscapeDiffusePaths.insert(std::move(canonical)).second;
}

void TerrainVariation::ClearMeshTextureCache()
{
	meshTextureCache.clear();
	meshTextureKeepAlive.clear();
	meshTextureGeneration.fetch_add(1, std::memory_order_release);
}

bool TerrainVariation::IsLandscapeDiffuseTexture(const char* a_path)
{
	if (a_path == nullptr || *a_path == '\0') {
		return false;
	}

	{
		const std::shared_lock lock(meshTextureMutex);
		if (auto it = meshTextureCache.find(a_path); it != meshTextureCache.end()) {
			return it->second;
		}
	}

	const std::unique_lock lock(meshTextureMutex);
	auto [it, inserted] = meshTextureCache.try_emplace(a_path, false);
	if (inserted) {
		// Only cliff faces, mountain slabs and textures painted on the landscape surface qualify, so branches and
		// roots sharing a landscape/ subfolder with a ground texture are left alone. A mesh copy of a ground
		// texture in another landscape/ subfolder still matches by file name.
		const auto canonical = CanonicaliseTexturePath(a_path);
		const auto fileName = GetFileName(canonical);
		it->second = landscapeDiffusePaths.contains(canonical) ||
		             (IsInLandscapeDirectory(canonical) && (IsCliffOrSlab(fileName) || landscapeDiffuseFileNames.contains(std::string(fileName))));
		meshTextureKeepAlive.emplace_back(a_path);
		if (it->second) {
			logger::debug("TerrainVariation: Mesh variation enabled for texture {}", a_path);
		}
	}

	return it->second;
}

void TerrainVariation::BSLightingShader_SetupGeometry(RE::BSRenderPass* a_pass)
{
	auto& descriptor = globals::state->permutationData.ExtraFeatureDescriptor;
	descriptor &= ~uint(State::ExtraFeatureDescriptors::TVMeshVariation);

	if (!loaded || settings.enableMeshSupport == 0 || a_pass == nullptr || a_pass->geometry == nullptr) {
		return;
	}

	auto& runtimeData = a_pass->geometry->GetGeometryRuntimeData();

	// Alpha tested draws are foliage cards and decals, where shifting UVs would be destructive
	auto& property0 = runtimeData.alphaProperty;
	if (property0 && property0->GetRTTI() == globals::rtti::NiAlphaPropertyRTTI.get() && static_cast<RE::NiAlphaProperty*>(property0.get())->GetAlphaTesting()) {
		return;
	}

	auto& property1 = runtimeData.shaderProperty;
	auto lightProperty = property1 && property1->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get() ? static_cast<RE::BSLightingShaderProperty*>(property1.get()) : nullptr;
	if (lightProperty == nullptr) {
		return;
	}

	using enum RE::BSShaderProperty::EShaderPropertyFlag;
	if (lightProperty->flags.any(kMultiTextureLandscape, kLODLandscape, kDecal, kDynamicDecal, kSkinned, kFace, kFaceGenRGBTint)) {
		return;
	}

	// Offsetting a UV only makes sense under wrap addressing
	auto material = static_cast<const RE::BSLightingShaderMaterialBase*>(lightProperty->GetBaseMaterial());
	if (material == nullptr || material->textureClampMode != static_cast<std::int32_t>(RE::BSGraphics::TextureAddressMode::kWrapSWrapT)) {
		return;
	}

	auto baseTexture = lightProperty->GetBaseTexture();
	if (baseTexture == nullptr) {
		return;
	}

	const char* key = baseTexture->name.c_str();
	if (baseTexture->name.empty() && material->textureSet) {
		key = material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
	}
	const uint32_t generation = meshTextureGeneration.load(std::memory_order_acquire);
	if (key != lastMeshTextureKey || generation != lastMeshTextureGeneration) {
		lastMeshTextureResult = IsLandscapeDiffuseTexture(key);
		lastMeshTextureKey = key;
		lastMeshTextureGeneration = generation;
	}
	if (lastMeshTextureResult) {
		descriptor |= uint(State::ExtraFeatureDescriptors::TVMeshVariation);
	}
}

struct TerrainVariation::Hooks
{
	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
		{
			globals::features::terrainVariation.BSLightingShader_SetupGeometry(Pass);
			func(This, Pass, RenderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct TESObjectLAND_SetupMaterial
	{
		static bool thunk(RE::TESObjectLAND* a_land)
		{
			const bool result = func(a_land);
			if (result && globals::features::terrainVariation.loaded) {
				globals::features::terrainVariation.TESObjectLAND_SetupMaterial(a_land);
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		logger::debug("TerrainVariation: Installed hooks - BSLightingShader_SetupGeometry");

		if (Util::IsSeasonsOfSkyrimLoaded()) {
			stl::detour_thunk<TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));
			logger::debug("TerrainVariation: Installed hooks - TESObjectLAND_SetupMaterial");
		}
	}
};

void TerrainVariation::PostPostLoad()
{
	Hooks::Install();

	logger::debug("TerrainVariation: Feature initialized");
}

void TerrainVariation::LoadSettings(json& o_json)
{
	settings = o_json;
}

void TerrainVariation::SaveSettings(json& o_json)
{
	o_json = settings;
}

void TerrainVariation::RestoreDefaultSettings()
{
	settings = {};
}

bool TerrainVariation::DrawFailLoadMessage() const
{
	return false;
}
