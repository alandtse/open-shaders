#include "IlluminationMaterialLoader.h"

#include "Globals.h"
#include "IlluminationMaterialCapture.h"
#include "RE/B/BGSTextureSet.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESLandTexture.h"

#include <atomic>
#include <thread>
#include <unordered_map>

namespace DX12
{
	namespace
	{
		using namespace DX12Native;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using TextureData = TruePBR::PBRTextureSetData;
		using ProjectionData = TruePBR::PBRMaterialObjectData;
		using Slot = RE::BSTextureSet::Texture;
		constexpr Slot kBase = Slot(0), kNormal = Slot(1), kEmission = Slot(2), kHeight = Slot(3),
		               kResponse = Slot(5), kFeatures0 = Slot(7), kFeatures1 = Slot(6);
		constexpr float kMaxScale = 3.f, kMaxColorScale = 10.f, kMaxDensity = 40.f, kMaxRandom = 5.f;
		constexpr uint32_t kWrapU = 2, kWrapV = 1;

		struct NifMaterial final : RE::BSLightingShaderMaterialBase
		{
			uint64_t original = 0;
			bool layered = false;
			std::array<float, 5> payload{ 1.f, 0.04f, 0.f, 0.f, 1.f };

			// LinkObject frees its temporary scrap allocation, so the interned copy needs its own heap storage.
			RE::BSShaderMaterial* Create() override { return new NifMaterial{}; }

			void CopyMembers(RE::BSShaderMaterial* source) override
			{
				BSLightingShaderMaterialBase::CopyMembers(source);
				if (IsMaterialOfType<NifMaterial>(source)) {
					const auto& nif = *static_cast<const NifMaterial*>(source);
					original = nif.original;
					layered = nif.layered;
					payload = nif.payload;
				}
			}

			void LoadBinary(RE::NiStream& stream) override
			{
				BSLightingShaderMaterialBase::LoadBinary(stream);
				if (layered) {
					constexpr auto kEnvironmentScaleVersion = 0x4A;
					stream.iStr->read(payload.data(), stream.header.version > kEnvironmentScaleVersion ? 5 : 4);
				}
			}

			void OnLoadTextureSet(uint64_t arg, RE::BSTextureSet* set) override
			{
				const auto valid = [](auto* link) {
					return link && netimmerse_cast<RE::BSTextureSet*>(static_cast<RE::NiObject*>(link));
				};
				if (textureSet && !valid(textureSet.get()))
					textureSet.reset();
				// Retain the incoming swap across vanilla loading. It can replace or clear the previous set.
				RE::NiPointer<RE::BSTextureSet> incoming{ valid(set) ? set : nullptr };
				BSLightingShaderMaterialBase::OnLoadTextureSet(arg, incoming.get());
				if (incoming) {
					auto* lock = reinterpret_cast<volatile long*>(&textureSetLock);
					while (_InterlockedCompareExchange(lock, 1, 0))
						std::this_thread::yield();
					std::swap(textureSet, incoming);
					_InterlockedExchange(lock, 0);
				}
			}

			uint32_t ComputeCRC32(uint32_t seed) override
			{
				if (textureSet && !netimmerse_cast<RE::BSTextureSet*>(static_cast<RE::NiObject*>(textureSet.get())))
					textureSet.reset();
				static constexpr std::array slots{ kNormal, kEmission, kHeight, kResponse, kFeatures0, kFeatures1 };
				constexpr size_t kHeaderWords = 4;
				std::array<uint32_t, kHeaderWords + std::tuple_size_v<decltype(payload)> + slots.size()> hash{};
				hash[0] = BSLightingShaderMaterialBase::ComputeCRC32(seed);
				hash[1] = uint32_t(original);
				hash[2] = uint32_t(original >> 32);
				hash[3] = uint32_t(layered);
				std::memcpy(hash.data() + kHeaderWords, payload.data(), sizeof(payload));
				if (textureSet) {
					size_t index = kHeaderWords + payload.size();
					for (const auto slot : slots) {
						const char* name = textureSet->GetTexturePath(slot);
						hash[index++] = name ? RE::BSCRC32<const char*>()(name) : 0;
					}
				}
				return RE::detail::GenerateCRC32({ reinterpret_cast<const uint8_t*>(hash.data()), sizeof(hash) });
			}
		};

		struct Projection
		{
			ProjectionData data;
			RE::BSMaterialObject::DIRECTIONAL_DATA direction;
		};

		struct TextureRecord
		{
			TextureData data{};
			bool configured = false;
		};

		struct Registry
		{
			std::unordered_map<RE::FormID, TextureRecord> sets;
			std::unordered_map<RE::FormID, Projection> projections;
			std::unordered_map<std::string, RE::FormID> land;
			std::unordered_map<std::string, RE::FormID> response;
		};
		Registry registry;
		std::atomic_bool indexed = false;

		const RE::BSFixedString& ProjectionTag()
		{
			static const RE::BSFixedString name("CS_DX12Projection");
			return name;
		}

		const RE::BSFixedString& DecalTag()
		{
			static const RE::BSFixedString name("CS_DX12Decal");
			return name;
		}

		RE::FormID FormTag(const RE::BSGeometry* geometry, const RE::BSFixedString& key)
		{
			const auto* extra = geometry && geometry->extraDataSize ? geometry->GetExtraData(key) : nullptr;
			if (extra && extra->GetRTTI() == globals::rtti::NiIntegerExtraDataRTTI.get())
				return RE::FormID(static_cast<const RE::NiIntegerExtraData*>(extra)->value);
			return 0;
		}

		std::string SlotPath(RE::BSTextureSet* set, Slot slot)
		{
			const auto* raw = set ? set->GetTexturePath(slot) : nullptr;
			auto path = raw ? Util::NormalizeTexturePath(raw) : std::string{};
			return Util::IsValidTexturePath(path) ? path : std::string{};
		}

		IlluminationLegacyInput ExtendedInput(const RE::BSShaderProperty& property, const RE::BSLightingShaderMaterialBase& lighting,
			const RE::BSGeometry* geometry)
		{
			const auto input = IlluminationLegacySlot(lighting);
			constexpr float kOpaqueAlpha = 0.999f;
			if (!input.flag || lighting.materialAlpha < kOpaqueAlpha || property.alpha < kOpaqueAlpha ||
				property.flags.any(Flag::kVertexLighting, Flag::kFace, Flag::kFaceGenRGBTint, Flag::kModelSpaceNormals, Flag::kTreeAnim,
					Flag::kEyeReflect, Flag::kHairTint, Flag::kDecal, Flag::kDynamicDecal, Flag::kMultiLayerParallax, Flag::kRefraction,
					Flag::kTempRefraction, Flag::kLODObjects, Flag::kHDLODObjects))
				return {};
			if (geometry) {
				const auto& alpha = geometry->GetGeometryRuntimeData().alphaProperty;
				const auto* name = geometry->name.c_str();
				if ((alpha && alpha->GetAlphaBlending()) || (input.flag == kPhysicalComplex && name && Util::IContains(name, "eye")))
					return {};
			}
			return input;
		}

		std::string LivePath(const RE::NiSourceTexture* texture)
		{
			const auto* name = texture ? texture->name.c_str() : nullptr;
			auto path = name ? Util::NormalizeTexturePath(name) : std::string{};
			return Util::IsValidTexturePath(path) ? path : std::string{};
		}

		void InsertUnique(auto& index, std::string path, RE::FormID id)
		{
			if (path.empty())
				return;
			auto [it, inserted] = index.try_emplace(std::move(path), id);
			if (!inserted && it->second != id)
				it->second = 0;
		}

		float Bounded(float value, float maximum = 1.f)
		{
			return std::isfinite(value) ? std::clamp(value, 0.f, maximum) : 0.f;
		}

		void PackGlint(const GlintParameters& glint, uint32_t& scaleDensity, uint32_t& roughnessRandom)
		{
			scaleDensity = PackHitUV({ Bounded(glint.screenSpaceScale, kMaxScale), Bounded(glint.logMicrofacetDensity, kMaxDensity) });
			roughnessRandom = PackHitUV({ Bounded(glint.microfacetRoughness), Bounded(glint.densityRandomization, kMaxRandom) });
		}

		void PackProjection(HitPhysicalParams& p, const Projection& projection)
		{
			const auto& data = projection.data;
			const auto& dir = projection.direction;
			p.flags |= kPhysicalProjected;
			const auto& color = dir.singlePassColor;
			p.projectedRG = PackHitUV({ Bounded(color.red * data.baseColorScale[0], kMaxColorScale),
				Bounded(color.green * data.baseColorScale[1], kMaxColorScale) });
			p.projectedBRoughness = PackHitUV({ Bounded(color.blue * data.baseColorScale[2], kMaxColorScale), Bounded(data.roughness) });
			p.projectedSpecular = PackHitUV({ Bounded(data.specularLevel), dir.noiseUVScale });
			p.projectionXY = PackHitUV({ dir.ProjectionDir.x, dir.ProjectionDir.y });
			p.projectionZFalloff = PackHitUV({ dir.ProjectionDir.z, dir.falloffScale });
			p.projectionScaleThreshold = PackHitUV({ dir.materialUVScale, dir.falloffBias });
			if (data.glintParameters.enabled) {
				p.flags |= kPhysicalProjectedGlint;
				PackGlint(data.glintParameters, p.projectedGlintScaleDensity, p.projectedGlintRoughnessRandom);
			}
		}

		void PackSurface(IlluminationPart& part, IlluminationPhysical& physical, const TextureData& data)
		{
			auto& p = physical.params;
			const bool coat = (p.flags & kPhysicalCoat) != 0;
			part.responseScales = PackHitUV({ Bounded(data.roughnessScale, kMaxScale), Bounded(data.specularLevel) });
			p.heightOffset = PackHitUV({ Bounded(data.displacementScale, kMaxScale), data.innerLayerDisplacementOffset });
			p.coatRoughnessSpecular = PackHitUV({ Bounded(data.coatRoughness), Bounded(data.coatSpecularLevel) });
			p.balanceFront = PackHitUV({ Bounded(data.subsurfaceBalance), Bounded(data.thinSurfaceSpecularWeight) });
			p.backRoughness = PackHitUV({ Bounded(data.thinSurfaceBackSpecularWeight), Bounded(data.thinSurfaceBackRoughnessScale, kMaxScale) });
			const auto& layer = coat ? data.coatColor : data.subsurfaceColor;
			p.layerRG = PackHitUV({ Bounded(layer.red), Bounded(layer.green) });
			p.layerBStrength = PackHitUV({ Bounded(layer.blue), Bounded(coat ? data.coatStrength : data.subsurfaceOpacity) });
			if (coat || (p.flags & kPhysicalHair))
				return;
			p.fuzzRG = PackHitUV({ Bounded(data.fuzzColor.red), Bounded(data.fuzzColor.green) });
			p.fuzzBWeight = PackHitUV({ Bounded(data.fuzzColor.blue), Bounded(data.fuzzWeight) });
			p.fuzzRoughness = PackHitUV({ data.fuzzRoughness < 0.f ? -1.f : Bounded(data.fuzzRoughness), 0.f });
			if (data.thinSurface)
				p.flags |= kPhysicalThin;
			if (data.foliage)
				p.flags |= kPhysicalFoliage;
			if ((p.flags & (kPhysicalThin | kPhysicalFoliage)) && !p.layerRG && !p.layerBStrength && !(p.flags & kPhysicalSubsurface)) {
				p.layerRG = kHitUnitScales;
				p.layerBStrength = PackHitUV({ 1.f, 0.f });
			}
			if (data.subsurfaceOpacity > 0.f)
				p.flags |= kPhysicalSubsurface;
			if (data.fuzzWeight > 0.f)
				p.flags |= kPhysicalFuzz;
			if (data.fuzzRoughnessTexture)
				p.flags |= kPhysicalFuzzMap;
			if (data.glintParameters.enabled) {
				p.flags |= kPhysicalGlint;
				PackGlint(data.glintParameters, p.glintScaleDensity, p.glintRoughnessRandom);
			}
		}

		void ResolveNif(const NifMaterial& nif, TextureData& data, uint32_t& flags)
		{
			const auto has = [&](Flag flag) { return (nif.original & uint64_t(flag)) != 0; };
			data.roughnessScale = nif.specularColorScale;
			data.specularLevel = nif.specularPower;
			data.displacementScale = nif.rimLightPower;
			const auto& values = nif.payload;
			if (has(Flag::kMultiLayerParallax)) {
				flags |= kPhysicalCoat;
				if (has(Flag::kSoftLighting))
					flags |= kPhysicalInterlayer;
				if (has(Flag::kBackLighting))
					flags |= kPhysicalCoatNormal;
				if (has(Flag::kEffectLighting))
					flags |= kPhysicalColoredCoat;
				data.coatColor = nif.specularColor;
				data.coatStrength = nif.subSurfaceLightRolloff;
				data.coatRoughness = values[0];
				data.coatSpecularLevel = values[1];
			} else if (has(Flag::kBackLighting)) {
				flags |= kPhysicalHair;
			} else {
				if (has(Flag::kAnisotropicLighting))
					flags |= kPhysicalThin;
				if (has(Flag::kEffectLighting))
					flags |= kPhysicalFoliage;
				if (has(Flag::kRimLighting)) {
					flags |= kPhysicalSubsurface;
					data.subsurfaceColor = nif.specularColor;
					data.subsurfaceOpacity = nif.subSurfaceLightRolloff;
				}
				if (has(Flag::kSoftLighting)) {
					flags |= kPhysicalFuzz;
					data.fuzzColor = { values[0], values[1], values[2] };
					data.fuzzWeight = values[3];
					data.fuzzRoughness = values[4] < 1.f ? values[4] : -1.f;
				} else if (has(Flag::kFitSlope)) {
					data.glintParameters.enabled = true;
					if (nif.layered)
						data.glintParameters = { true, values[0], values[1], values[2], values[3] };
				}
			}
		}

		void ApplyPropertyOverrides(TextureData& data, const RE::BSShaderProperty& property)
		{
			const auto floats = [&](const char* name, uint32_t count) -> const float* {
				const auto* extra = property.GetExtraData(name);
				const auto* array = extra ? netimmerse_cast<const RE::NiFloatsExtraData*>(extra) : nullptr;
				if (!array || !array->value || array->size != count ||
				    !std::ranges::all_of(std::span(array->value, count), [](float value) { return std::isfinite(value); }))
					return nullptr;
				return array->value;
			};
			if (const auto* thin = floats("PBRThinSurface", 4)) {
				data.subsurfaceBalance = thin[0];
				data.thinSurfaceSpecularWeight = thin[1];
				data.thinSurfaceBackSpecularWeight = thin[2];
				data.thinSurfaceBackRoughnessScale = thin[3];
			}
			if (const auto* fuzz = floats("PBRFuzz", 2); fuzz && (fuzz[1] == 0.f || fuzz[1] == 1.f)) {
				data.fuzzRoughness = fuzz[0];
				data.fuzzRoughnessTexture = fuzz[1] != 0.f;
			}
		}

		void CaptureSlots(IlluminationPhysical& physical, RE::BSTextureSet* set)
		{
			physical.normalPath = SlotPath(set, kNormal);
			physical.heightPath = SlotPath(set, kHeight);
			physical.featurePath = SlotPath(set, kFeatures0);
			physical.feature2Path = SlotPath(set, kFeatures1);
		}
	}

	struct IlluminationPlacement
	{
		struct Swap
		{
			uint32_t ordinal;
			std::string name;
			std::string base, response, glow;
			IlluminationPhysical auxiliary;
			RE::FormID form;
		};
		RE::FormID projection = 0;
		std::string key;
		std::vector<Swap> swaps;
	};

	std::shared_ptr<const IlluminationPlacement> CaptureIlluminationPlacement(const RE::TESObjectSTAT& object, const std::string& path)
	{
		if (!indexed.load())
			return {};
		const auto* projected = object.data.materialObj;
		const auto projection = projected && registry.projections.contains(projected->GetFormID()) ? projected->GetFormID() : 0u;
		constexpr uint32_t kMaxSwaps = 256;
		const auto count = object.alternateTextures && object.numAlternateTextures <= kMaxSwaps ? object.numAlternateTextures : 0u;
		if (!projection && !count)
			return {};

		auto placement = std::make_shared<IlluminationPlacement>();
		placement->projection = projection;
		placement->key = std::format("{}|{:08x}", path, object.GetFormID());
		for (uint32_t i = 0; i < count; ++i) {
			const auto& entry = object.alternateTextures[i];
			auto* set = entry.textureSet;
			auto base = SlotPath(set, kBase);
			if (base.empty())
				continue;
			auto& swap = placement->swaps.emplace_back();
			swap.ordinal = entry.index3D;
			if (const auto* name = entry.name3D.c_str())
				swap.name = name;
			swap.base = std::move(base);
			swap.form = set->GetFormID();
			swap.response = SlotPath(set, kResponse);
			swap.glow = SlotPath(set, kEmission);
			CaptureSlots(swap.auxiliary, set);
		}
		return placement;
	}

	const std::string& IlluminationPlacementKey(const IlluminationPlacement& placement)
	{
		return placement.key;
	}

	RE::BSLightingShaderMaterialBase* MakeIlluminationMaterial(uint64_t flags, bool layered)
	{
		auto* heap = globals::game::memoryManager->GetThreadScrapHeap();
		auto* storage = static_cast<NifMaterial*>(heap->Allocate(sizeof(NifMaterial), alignof(NifMaterial)));
		if (!storage)
			throw std::bad_alloc{};
		auto* material = std::construct_at(storage);
		material->textureSetLock = 0;
		material->original = flags;
		material->layered = layered;
		return material;
	}

	void CopyIlluminationGrass(RE::BSLightingShaderProperty* lightingProperty, RE::BSLightingShaderProperty* grassProperty)
	{
		if (!lightingProperty || !grassProperty || !IsMaterialOfType<NifMaterial>(lightingProperty->material))
			return;
		NifMaterial material{};
		material.CopyMembers(lightingProperty->material);
		if (const auto* generated = grassProperty->material; generated && generated->GetType() == RE::BSShaderMaterial::Type::kLighting) {
			const auto* lighting = static_cast<const RE::BSLightingShaderMaterialBase*>(generated);
			if (lighting->diffuseTexture)
				material.diffuseTexture = lighting->diffuseTexture;
			material.textureClampMode = lighting->textureClampMode;
		}
		grassProperty->SetMaterial(&material, true);
		grassProperty->flags.set(Flag::kVertexLighting);
		if (lightingProperty->flags.any(Flag::kOwnEmit) && lightingProperty->emissiveColor && grassProperty->emissiveColor) {
			*grassProperty->emissiveColor = *lightingProperty->emissiveColor;
			grassProperty->emissiveMult = lightingProperty->emissiveMult;
			grassProperty->flags.set(Flag::kOwnEmit);
		}
	}

	void TagIlluminationDecal(RE::BSGeometry* geometry, RE::BGSTextureSet* set)
	{
		if (!geometry || !IlluminationTextureSet(set))
			return;
		const auto& key = DecalTag();
		RE::NiPointer<RE::NiIntegerExtraData> tag{ RE::NiIntegerExtraData::Create(key, int32_t(set->GetFormID())) };
		if (tag) {
			geometry->RemoveExtraData(key);
			geometry->AddExtraData(tag.get());
		}
	}

	void TagIlluminationProjection(RE::NiAVObject* root, RE::BGSMaterialObject* object)
	{
		if (!root || !object || !object->directionalData.singlePass || !indexed.load() ||
		    !registry.projections.contains(object->GetFormID()))
			return;
		const auto& key = ProjectionTag();
		RE::NiPointer<RE::NiIntegerExtraData> tag{ RE::NiIntegerExtraData::Create(key, int32_t(object->GetFormID())) };
		if (tag)
			RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* geometry) {
				geometry->RemoveExtraData(key);
				geometry->AddExtraData(tag.get());
				return RE::BSVisit::BSVisitControl::kContinue;
			});
	}

	void IndexIlluminationLandMaterials()
	{
		auto* data = RE::TESDataHandler::GetSingleton();
		if (!data || indexed.load())
			return;
		std::unordered_map<std::string, TextureData> sets;
		std::unordered_map<std::string, ProjectionData> projections;
		ReadIlluminationDefinitions(sets, projections);
		for (auto* set : data->GetFormArray<RE::BGSTextureSet>()) {
			if (!set)
				continue;
			const auto* id = set->GetFormEditorID();
			const auto it = id ? sets.find(Util::ToLowerAscii(id)) : sets.end();
			auto response = SlotPath(set, kResponse);
			if (it != sets.end())
				registry.sets.emplace(set->GetFormID(), TextureRecord{ it->second, true });
			else if (response.ends_with("_rmaos.dds"))
				registry.sets.try_emplace(set->GetFormID());
			InsertUnique(registry.response, std::move(response), it == sets.end() ? 0u : set->GetFormID());
		}
		for (auto* object : data->GetFormArray<RE::BGSMaterialObject>()) {
			if (!object || !object->directionalData.singlePass)
				continue;
			const auto* id = object->GetFormEditorID();
			const auto it = id ? projections.find(Util::ToLowerAscii(id)) : projections.end();
			if (it != projections.end())
				registry.projections.emplace(object->GetFormID(), Projection{ it->second, object->directionalData });
		}
		if (auto* set = RE::TESForm::LookupByEditorID<RE::BGSTextureSet>("DefaultPBRLand");
		    set && registry.sets.contains(set->GetFormID()) && !SlotPath(set, kBase).empty() && !SlotPath(set, kResponse).empty()) {
			if (auto* land = GetDefaultLandTexture())
				land->textureSet = set;
		}
		for (const auto* land : data->GetFormArray<RE::TESLandTexture>()) {
			if (auto* set = land ? land->textureSet : nullptr)
				InsertUnique(registry.land, SlotPath(set, kBase), set->GetFormID());
		}
		indexed.store(true);
		logger::info("[Raytraced Illumination] Indexed {} texture sets ({} JSON records), {} of {} projections and {} land paths",
			registry.sets.size(), sets.size(), registry.projections.size(), projections.size(), registry.land.size());
	}

	bool IlluminationMaterialsReady()
	{
		return indexed.load();
	}

	const TextureData* IlluminationTextureSet(const RE::BGSTextureSet* set)
	{
		if (set && indexed.load()) {
			const auto it = registry.sets.find(set->GetFormID());
			if (it != registry.sets.end())
				return &it->second.data;
		}
		return nullptr;
	}

	bool IsIlluminationPhysicalDraw(const RE::BSGeometry* geometry)
	{
		const auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
		if (!property || !property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return false;
		if (IsMaterialOfType<NifMaterial>(property->material) || (geometry->extraDataSize && FormTag(geometry, DecalTag())))
			return true;
		const auto linked = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material)->GetTextureSet();
		auto* textures = linked ? netimmerse_cast<RE::BSTextureSet*>(static_cast<RE::NiObject*>(linked.get())) : nullptr;
		if (!textures)
			return false;
		const auto* name = textures->GetTexturePath(kResponse);
		constexpr std::string_view suffix = "_rmaos.dds";
		const std::string_view path = name ? name : "";
		if (path.size() >= suffix.size() && Util::IEquals(path.substr(path.size() - suffix.size()), suffix))
			return true;
		static const auto* shaderSet = REL::Relocation<const RE::NiRTTI*>{ RE::BSShaderTextureSet::Ni_RTTI }.get();
		if (textures->GetRTTI() == shaderSet)
			return false;
		return IlluminationTextureSet(skyrim_cast<RE::BGSTextureSet*>(textures)) != nullptr;
	}

	bool IsIlluminationExtendedDraw(const RE::BSGeometry* geometry)
	{
		const auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
		if (!property || !property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return false;
		const auto& lighting = *static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
		const auto input = ExtendedInput(*property, lighting, geometry);
		if (!input.flag)
			return false;
		if (const auto* name = input.texture ? input.texture->name.c_str() : nullptr; name && *name)
			return IlluminationLegacyMap(name);
		const auto linked = lighting.GetTextureSet();
		auto* textures = linked ? netimmerse_cast<RE::BSTextureSet*>(static_cast<RE::NiObject*>(linked.get())) : nullptr;
		const auto* name = textures ? textures->GetTexturePath(input.flag == kPhysicalComplex ? kResponse : kHeight) : nullptr;
		return name && IlluminationLegacyMap(name);
	}

	void CaptureIlluminationLayer(IlluminationPart& part, RE::BGSTextureSet* set)
	{
		if (!set && indexed.load() && !part.path.empty()) {
			const auto it = registry.land.find(part.path);
			if (it != registry.land.end() && it->second)
				set = RE::TESForm::LookupByID<RE::BGSTextureSet>(it->second);
		}
		if (auto path = SlotPath(set, kBase); !path.empty())
			part.path = std::move(path);
		part.flags |= IlluminationSurface(part.path);
		const auto* data = IlluminationTextureSet(set);
		if (!set || part.path.empty())
			return;
		part.responsePath = IlluminationResponsePath(set->GetTexturePath(kResponse), data != nullptr);
		if (!data && part.responsePath.empty())
			return;
		auto physical = std::make_shared<IlluminationPhysical>();
		physical->params.flags = kPhysicalMarked;
		CaptureSlots(*physical, set);
		PackSurface(part, *physical, data ? *data : TextureData{});
		part.physical = std::move(physical);
	}

	void CapturePhysicalMaterial(IlluminationPart& part, const RE::BSShaderProperty& property,
		const RE::BSLightingShaderMaterialBase& lighting, RE::BSTextureSet* textures, const RE::BSGeometry* geometry,
		const IlluminationPlacement* placement, uint32_t ordinal)
	{
		const auto* nif = IsMaterialOfType<NifMaterial>(&lighting) ? static_cast<const NifMaterial*>(&lighting) : nullptr;
		const auto decal = FormTag(geometry, DecalTag());
		auto* set = decal ? RE::TESForm::LookupByID<RE::BGSTextureSet>(decal) : nullptr;
		if (set)
			textures = set;
		else if (textures)
			set = skyrim_cast<RE::BGSTextureSet*>(textures);

		// Inferred TXST records identify a response map, but must not overwrite NIF constants.
		const auto configured = [nif](RE::FormID id) -> const TextureData* {
			if (!id || !indexed.load())
				return nullptr;
			const auto it = registry.sets.find(id);
			if (it == registry.sets.end() || (nif && !it->second.configured))
				return nullptr;
			return &it->second.data;
		};
		const auto* config = configured(set ? set->GetFormID() : 0u);
		if (textures) {
			part.responsePath = IlluminationResponsePath(textures->GetTexturePath(kResponse), nif || config);
			if (!config && !set && !nif && indexed.load() && !part.responsePath.empty()) {
				const auto it = registry.response.find(part.responsePath);
				if (it != registry.response.end() && it->second)
					config = configured(it->second);
			}
		}
		const IlluminationPlacement::Swap* swap = nullptr;
		if (placement) {
			for (const auto& candidate : placement->swaps) {
				if (candidate.ordinal != ordinal || (!candidate.name.empty() &&
				    (!geometry || !geometry->name.c_str() || !Util::IEquals(candidate.name, geometry->name.c_str()))))
					continue;
				swap = &candidate;
				config = configured(swap->form);
				part.path = swap->base;
				part.responsePath = IlluminationResponsePath(swap->response.c_str(), nif || config);
				part.flags = (part.flags & ~(kIlluminationIce | kIlluminationSnow)) | IlluminationSurface(part.path);
				break;
			}
		}
		const auto projection = placement ? placement->projection : FormTag(geometry, ProjectionTag());
		const bool authored = nif || config || !part.responsePath.empty();
		const auto legacy = !authored && !decal && !(part.flags & kIlluminationTranslucent) ?
		                        ExtendedInput(property, lighting, geometry) : IlluminationLegacyInput{};
		std::string height;
		if (legacy.flag) {
			const bool complex = legacy.flag == kPhysicalComplex;
			if (swap) {
				height = complex ? swap->response : swap->auxiliary.heightPath;
			} else {
				height = LivePath(legacy.texture);
				if (height.empty())
					height = SlotPath(textures, complex ? kResponse : kHeight);
			}
			if (!IlluminationLegacyMap(height))
				height.clear();
		}
		uint32_t flags = authored ? kPhysicalMarked : (!height.empty() ? legacy.flag : 0u);
		if (!(lighting.textureClampMode & kWrapU))
			flags |= kPhysicalClampU;
		if (!(lighting.textureClampMode & kWrapV))
			flags |= kPhysicalClampV;
		if (!flags && !projection && !part.Glows())
			return;

		auto physical = std::make_shared<IlluminationPhysical>();
		TextureData data{};
		if (nif)
			ResolveNif(*nif, data, flags);
		if (config)
			data = *config;
		if (authored) {
			ApplyPropertyOverrides(data, property);
			if (swap)
				*physical = swap->auxiliary;
			else
				CaptureSlots(*physical, textures);
			if (property.flags.any(Flag::kOwnEmit)) {
				part.flags |= kIlluminationSelfLit;
				part.glowPath = swap ? swap->glow : SlotPath(textures, kEmission);
				if (part.glowPath.empty())
					part.emission = {};
			}
			if (decal) {
				if (auto path = SlotPath(set, kBase); !path.empty())
					part.path = std::move(path);
				if (auto glow = SlotPath(set, kEmission); !glow.empty()) {
					part.glowPath = std::move(glow);
					part.emission = float3{ 1.f, 1.f, 1.f };
					part.flags |= kIlluminationSelfLit;
				}
			}
		}
		if (property.flags.any(Flag::kVertexColors))
			flags |= kPhysicalVertexColor;
		if (property.flags.any(Flag::kVertexAlpha) && property.flags.none(Flag::kTreeAnim, Flag::kLODObjects, Flag::kHDLODObjects))
			flags |= kPhysicalVertexAlpha;
		if (property.flags.any(Flag::kModelSpaceNormals))
			flags |= kPhysicalModelNormal;
		if (property.flags.any(Flag::kFace, Flag::kFaceGenRGBTint))
			flags |= kPhysicalSkin;
		if (decal || property.flags.any(Flag::kDecal, Flag::kDynamicDecal))
			flags |= kPhysicalDecal;
		physical->params.flags = flags;
		if (!height.empty()) {
			const auto& rgb = lighting.specularColor;
			const auto response = IlluminationLegacyResponse(property.flags.any(Flag::kSpecular), lighting.specularPower,
				lighting.specularColorScale * std::max({ rgb.red, rgb.green, rgb.blue }));
			part.responseScales = PackHitUV({ response[0], response[1] });
			physical->params.heightOffset = PackHitUV({ 1.f, Bounded(legacy.environmentScale, kMaxColorScale) });
			physical->heightPath = std::move(height);
			physical->normalPath = swap ? swap->auxiliary.normalPath : LivePath(lighting.normalTexture.get());
			if (!swap && physical->normalPath.empty())
				physical->normalPath = SlotPath(textures, kNormal);
		} else {
			PackSurface(part, *physical, data);
		}
		if (projection && indexed.load()) {
			if (const auto it = registry.projections.find(projection); it != registry.projections.end())
				PackProjection(physical->params, it->second);
		}
		part.physical = std::move(physical);
	}
}
