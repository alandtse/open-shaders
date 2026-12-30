#include "NativeLLF.h"

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "CSEditor/EditorWindow.h"
#include "Features/DX12/AdaptiveWorkloadBudget.h"
#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12ControlMode.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Features/DX12/DX12TaskScheduler.h"
#include "Features/LightLimitFix/Common.h"
#include "Features/LightLimitFix/RadiusMath.h"
#include "Features/LightLimitFix/ShadowCasterManager.h"
#include "Features/LightLimitFix/ShadowCasterMath.h"
#include "Globals.h"
#include "NativeLightDeliveryPolicy.h"
#include "RE/B/BSShadowLight.h"
#include "RE/N/NiPointLight.h"
#include "RE/P/PlayerCamera.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESWorldSpace.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/PerfUtils.h"
#include "Utils/PointLightFlags.h"
#include "Utils/TracyZones.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace NativeLLF
{
	namespace
	{
		using F = PointLightFlags::Flags;
		using Policy::AuthoredLight;

		template <typename T>
		static bool ReadLightTransform(T& lightData, float* projOut, float* invOut)
		{
			if (lightData.shadowmapDescriptors.empty())
				return false;
			const DirectX::XMMATRIX proj = DirectX::XMLoadFloat4x4(Util::AsReal(&lightData.shadowmapDescriptors[0].lightTransform));
			DirectX::XMFLOAT4X4 out;
			DirectX::XMStoreFloat4x4(&out, proj);
			std::memcpy(projOut, &out, sizeof(out));
			DirectX::XMStoreFloat4x4(&out, DirectX::XMMatrixInverse(nullptr, proj));
			std::memcpy(invOut, &out, sizeof(out));
			return true;
		}

		bool GetEngineLightProjection(RE::BSShadowLight* light, float* projOut, float* invOut)
		{
			return globals::game::isVR ? ReadLightTransform(light->GetVRRuntimeData(), projOut, invOut) :
			                             ReadLightTransform(light->GetRuntimeData(), projOut, invOut);
		}

		struct CreatePointLight
		{
			static RE::NiPointLight* thunk(RE::TESObjectLIGH* authored, RE::TESObjectREFR* reference, RE::NiAVObject* root,
				bool forceDynamic, bool useLightRadius, bool affectRequesterOnly)
			{
				auto* light = func(authored, reference, root, forceDynamic, useLightRadius, affectRequesterOnly);
				if (authored && root && light) {
					LLFCommon::InitializeRuntimeLightData(light, authored);
					Get().ObserveLightCreation(light, *authored);
				}
				return light;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct GetLightLuminance
		{
			static float thunk(RE::BSLight* source, RE::NiPoint3* target, RE::NiLight* reference)
			{
				if (source->pointLight && target) {
					if (auto* light = source->light.get()) {
						if (const auto luminance = Get().GetPointLuminance(light, reference, *target)) {
							source->luminance = *luminance;
							return *luminance;
						}
					}
				}
				return func(source, target, reference);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct GetSceneLuminance
		{
			static float thunk(RE::ShadowSceneNode* node, RE::NiPoint3& target, int& hits, float& sunlight,
				float& lightLevel, RE::NiLight& reference, int32_t shadowMask)
			{
				auto result = func(node, target, hits, sunlight, lightLevel, reference, shadowMask);
				if (globals::shaderCache->IsEnabled())
					Get().AddSupplementalLuminance(node, &reference, target, hits, result);
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		AuthoredLight ReadAuthored(const RE::TESObjectLIGH& light)
		{
			auto result = Policy::MakeAuthoredLight(light.formID,
				light.data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kInverseSquare)),
				light.data.flags.any(RE::TES_LIGHT_FLAGS::kSpotlight, RE::TES_LIGHT_FLAGS::kSpotShadow),
				light.data.fallofExponent, light.data.fov,
				light.data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kLinear)),
				light.data.flags.any(RE::TES_LIGHT_FLAGS::kSpotShadow, RE::TES_LIGHT_FLAGS::kHemiShadow, RE::TES_LIGHT_FLAGS::kOmniShadow));
			result.flickers = !light.GetNoFlicker();
			result.portalStrict = light.data.flags.any(RE::TES_LIGHT_FLAGS::kPortalStrict);
			result.startsUnlit = light.data.flags.any(RE::TES_LIGHT_FLAGS::kOffByDefault, RE::TES_LIGHT_FLAGS::kNegative);
			result.movementAmplitude = light.data.flickerMovementAmplitude;
			return result;
		}

		std::optional<float3> PlacedPosition(const RE::TESObjectREFR& ref)
		{
			const auto p = ref.GetPosition();
			if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
				return std::nullopt;
			return float3{ p.x, p.y, p.z };
		}

		void ReadOwner(const RE::NiLight* light, uint32_t& owner, uint32_t& placed, const RE::TESObjectLIGH*& authoredBase,
			bool* carried = nullptr, std::optional<float3>* position = nullptr) noexcept
		{
			__try {
				if (auto* ref = Util::FindSceneOwner(light)) {
					owner = ref->GetFormID();
					if (carried)
						*carried = ref->IsActor();
					auto* base = ref->GetObjectReference();
					if (const auto* form = base ? base->As<RE::TESObjectLIGH>() : nullptr) {
						placed = owner;
						authoredBase = form;
						if (position)
							*position = PlacedPosition(*ref);
					}
				}
			} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {}
		}

		float4 MakeCone(float3 axis, float scaleSquared)
		{
			const float lengthSquared = axis.x * axis.x + axis.y * axis.y + axis.z * axis.z;
			if (!std::isfinite(lengthSquared) || lengthSquared <= 1e-8f || !std::isfinite(scaleSquared) || scaleSquared <= 0.0f)
				return {};
			const float inverseLength = 1.0f / std::sqrt(lengthSquared);
			return { axis.x * inverseLength, axis.y * inverseLength, axis.z * inverseLength, scaleSquared };
		}

		struct SpotObservation
		{
			std::array<float, 16> projection{};
			float3 fallbackAxis{};
			float fallbackFov = 90.0f;
			bool hasProjection = false;

			bool Same(const SpotObservation& other) const
			{
				return hasProjection == other.hasProjection && projection == other.projection &&
				       fallbackAxis == other.fallbackAxis && fallbackFov == other.fallbackFov;
			}
		};

		SpotObservation ObserveSpot(RE::BSShadowLight* spot, bool frustum, const RE::NiLight& light,
			const std::optional<AuthoredLight>& authored)
		{
			SpotObservation input;
			const auto& r = light.world.rotate.entry;
			input.fallbackAxis = float3{ r[0][1], r[1][1], r[2][1] };
			input.fallbackFov = authored && authored->spot ? authored->coneFov : 90.0f;
			if (frustum) {
				std::array<float, 16> inverse{};
				input.hasProjection = GetEngineLightProjection(spot, input.projection.data(), inverse.data()) &&
				                      std::ranges::all_of(input.projection, [](float x) { return std::isfinite(x); });
				if (!input.hasProjection)
					input.projection = {};
			}
			return input;
		}

		float4 EvaluateSpot(const SpotObservation& input)
		{
			if (input.hasProjection) {
				const auto& projection = input.projection;
				const float3 axis{ projection[3], projection[7], projection[11] };
				const float3 x{ projection[0], projection[4], projection[8] };
				const float3 y{ projection[1], projection[5], projection[9] };
				const auto dot = [](const float3& a, const float3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
				const float forward2 = dot(axis, axis);
				if (forward2 > 1e-8f) {
					const float x2 = std::max(0.0f, dot(x, x) - dot(x, axis) * dot(x, axis) / forward2);
					const float y2 = std::max(0.0f, dot(y, y) - dot(y, axis) * dot(y, axis) / forward2);
					const auto cone = MakeCone(axis, (x2 + y2) / (2.0f * forward2));
					if (cone.w > 0.0f)
						return cone;
				}
			}
			const float tangent = std::tan(input.fallbackFov * std::numbers::pi_v<float> / 360.0f);
			return MakeCone(input.fallbackAxis, 1.0f / (tangent * tangent));
		}

		void SetWorldPosition(ClusteredLighting::NativeLightData& light, const float3& position)
		{
			light.positionWS[0].data = position;
			light.positionWS[1].data = position;
		}

		void ReadRaster(DX12::PreparedLight& light, const ClusteredLighting::NativeLightData& raster)
		{
			light.color = raster.color;
			light.fade = raster.fade;
			light.radius = raster.radius;
			light.emitterRadius = std::sqrt(std::max(raster.sizeBias, 0.0f));
			light.flags = raster.lightFlags.underlying();
			light.nativeSpot = raster.nativeSpot;
		}

		std::atomic<uint64_t> publicationSerial{ 0 }, rasterSerial{ 0 };

		float ConeFalloff(const Source& source, const float3& direction, float distanceSquared)
		{
			if (!source.spot)
				return 1.0f;
			if (!source.projectionValid || distanceSquared <= 1e-8f)
				return 0.0f;

			const auto& cone = source.light.nativeSpot;
			const float3 axis{ cone.x, cone.y, cone.z };
			const float cosine = axis.Dot(direction) / std::sqrt(distanceSquared);
			if (cosine <= 0.0f)
				return 0.0f;

			const float cosineSquared = std::min(cosine * cosine, 1.0f);
			return std::clamp(1.0f - (1.0f - cosineSquared) * cone.w /
										 std::max(cosineSquared, 1e-6f),
				0.0f, 1.0f);
		}

		float EvaluateEmitterLuminance(const Source& source, const ClusteredLighting::NativeLightData& data,
			const RE::NiPoint3& target, bool particle)
		{
			const auto& emitter = source.light;
			const float3 direction{ target.x - emitter.position.x, target.y - emitter.position.y, target.z - emitter.position.z };
			const float distanceSquared = direction.Dot(direction);
			const float cone = ConeFalloff(source, direction, distanceSquared);
			float attenuation;
			if (particle) {
				attenuation = ISLMath::ParticleFalloff(distanceSquared, data.radius);
			} else if (data.lightFlags.any(F::InverseSquare)) {
				const float fade = std::clamp((data.radius - std::sqrt(distanceSquared)) * data.fadeZone, 0.0f, 1.0f);
				attenuation = ISLMath::ScaledUnitsSq * fade * fade * (3.0f - 2.0f * fade) /
				              std::max(distanceSquared + data.sizeBias, 1e-6f);
			} else {
				attenuation = std::clamp(1.0f - distanceSquared * data.invRadius * data.invRadius, 0.0f, 1.0f);
			}
			const float3 weights = particle ? float3{ ISLMath::kLuminanceRed, ISLMath::kLuminanceGreen, ISLMath::kLuminanceBlue } :
			                                  float3{ 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f };
			const float meanColor = emitter.color.Dot(weights);
			const float luminance = meanColor * emitter.fade * attenuation * cone;
			return std::isfinite(luminance) ? std::max(luminance, 0.0f) : 0.0f;
		}

		struct GameplayEmitter
		{
			const Source* source = nullptr;
			const ClusteredLighting::NativeLightData* raster = nullptr;
		};

		GameplayEmitter GetGameplayEmitter(const Frame& frame, uint32_t group)
		{
			if (frame.gameplay) {
				if (group >= frame.gameplay->slots.size())
					return {};
				const auto slot = frame.gameplay->slots[group];
				if (slot.excluded)
					return { &frame.gameplay->sources[slot.index], &frame.gameplay->raster[slot.index] };
				group = slot.index;
			}
			return group < frame.sources.size() ? GameplayEmitter{ &frame.sources[group], &frame.raster[group] } : GameplayEmitter{};
		}

		bool Valid(const ClusteredLighting::NativeLightData& value)
		{
			return !value.lightFlags.any(F::Disabled) && std::isfinite(value.radius) && value.radius > 1e-4f &&
			       std::isfinite(value.fade) && value.fade > 0.0f &&
			       std::isfinite(value.color.x) && std::isfinite(value.color.y) && std::isfinite(value.color.z) &&
			       (value.color.x + value.color.y + value.color.z) * value.fade > 1e-4f;
		}

		uint32_t SceneScope(const Util::PlayerSpatialLocation& location)
		{
			return location.worldspace ? location.worldspace->GetFormID() : location.cell->GetFormID();
		}

		float LitLodDimmer(RE::BSLight* source, bool tracedVisibility)
		{
			return Policy::LitLodDimmer(source->lodDimmer, tracedVisibility, [source] { return ShadowCasterManager::IsShadowLightType(source); });
		}
	}

	void InstallEngineLightHooks()
	{
		stl::detour_thunk<CreatePointLight>(REL::RelocationID(17208, 17610));
		stl::detour_thunk<GetLightLuminance>(REL::RelocationID(101303, 108292));
		stl::write_thunk_call<GetSceneLuminance>(
			REL::RelocationID(38900, 39946).address() + REL::Relocate(0x1C9, 0x1D3));
		Get().InstallParticleInput();
	}

	Producer& Get()
	{
		static Producer producer;
		return producer;
	}

	void Producer::InstallParticleInput()
	{
		particleInput.Install();
	}

	void Producer::ConfigureInputs(const ParticleLighting::Settings& particles, const Util::PlacedLightSettings& placed)
	{
		particleInput.Configure(particles);
		placedSettings = placed;
		inputSettingsRevision.fetch_add(1, std::memory_order_release);
	}

	void Producer::AdvanceParticleInput()
	{
		std::scoped_lock lock(particleBatchMutex);
		particleInput.AdvanceFrame();
	}

	void Producer::ObserveLightCreation(RE::NiLight* light, const RE::TESObjectLIGH& authored)
	{
		if (!light)
			return;
		CacheMetadata(light, ReadAuthored(authored));
	}

	void Producer::CacheMetadata(RE::NiLight* light, const Policy::AuthoredLight& authored)
	{
		try {
			std::scoped_lock lock(metadataMutex);
			if (metadata.size() < Policy::kMetadataCapacityMultiplier * DX12::kMaxPreparedLights || metadata.contains(light))
				metadata.insert_or_assign(light, MetadataEntry{ RE::NiPointer<RE::NiLight>(light), authored, metadataFrame });
		} catch (const std::exception& e) {
			logger::warn("[NativeLLF] Authored light observation failed: {}", e.what());
		}
	}

	std::optional<AuthoredLight> Producer::FindMetadata(RE::NiLight* light, std::optional<const RE::TESObjectLIGH*> authoredBaseHint)
	{
		{
			std::scoped_lock lock(metadataMutex);
			if (auto it = metadata.find(light); it != metadata.end()) {
				it->second.lastSeen = metadataFrame;
				return it->second.authored;
			}
		}
		const auto formID = PointLightFlags::GetRuntimeLightFormID(light);
		const auto* base = authoredBaseHint.value_or(nullptr);
		const auto* form = formID && base && base->GetFormID() == formID ? base :
		                                                                   (formID ? RE::TESForm::LookupByID<RE::TESObjectLIGH>(formID) : nullptr);
		if (!form) {
			uint32_t owner = 0, placed = 0;
			if (!authoredBaseHint)
				ReadOwner(light, owner, placed, base);
			form = base;
		}
		if (!form)
			return std::nullopt;
		const auto authored = ReadAuthored(*form);
		CacheMetadata(light, authored);
		return authored;
	}

	struct Producer::LightInput
	{
		ClusteredLighting::NativeLightData value{};
		SpotObservation spot;
		float cutoff = 1.0f, size = 1.0f;
		float lodDimmer = 1.0f, placedScale = 1.0f;
		bool castsShadow = false;

		bool Same(const LightInput& other) const
		{
			return cutoff == other.cutoff && size == other.size && castsShadow == other.castsShadow &&
			       lodDimmer == other.lodDimmer && placedScale == other.placedScale &&
			       (!value.lightFlags.any(F::Spot) || spot.Same(other.spot)) &&
			       std::memcmp(&value, &other.value, sizeof(value)) == 0;
		}
	};

	Producer::LightInput Producer::ObserveLight(RE::BSLight* source, RE::NiLight* light,
		const std::optional<Policy::AuthoredLight>& authored)
	{
		const auto& raw = light->GetLightRuntimeData();
		LLFCommon::RuntimeLightDataExt snapshot{};
		snapshot.diffuse = raw.diffuse;
		snapshot.radius = raw.radius.x;
		snapshot.fade = raw.fade;
		snapshot.size = authored ? authored->size : 1.0f;
		snapshot.cutoffOverride = authored ? authored->cutoff : 1.0f;
		if (authored) {
			snapshot.lighFormId = authored->formID;
			if (authored->inverseSquare)
				snapshot.flags.set(F::InverseSquare);
			if (authored->linear)
				snapshot.flags.set(F::Linear);
			if (authored->spot)
				snapshot.flags.set(F::Spot);
		}
		if (PointLightFlags::GetRuntimeLightFlags(light) & PointLightFlags::ToMask(F::Initialised)) {
			const auto* ext = LLFCommon::RuntimeLightDataExt::Get(light);
			snapshot.flags = ext->flags;
			snapshot.size = ext->size;
			snapshot.cutoffOverride = ext->cutoffOverride;
			snapshot.lighFormId = ext->lighFormId;
		}
		const auto& editor = EditorWindow::GetSingleton()->lightEditor;
		editor.ApplyOverrides(light, &snapshot);
		LightInput input;
		auto& result = input.value;
		result.lightFlags = snapshot.flags;
		result.lightFlags.reset(F::Shadow);
		result.lightFlags.set(!source->affectWater, F::NoWater);
		result.color = float3{ snapshot.diffuse.red, snapshot.diffuse.green, snapshot.diffuse.blue };
		result.radius = snapshot.radius;
		result.fade = snapshot.fade;
		auto* shadowLight = skyrim_cast<RE::BSShadowLight*>(source);
		const bool inverse = result.lightFlags.any(F::InverseSquare);
		if ((inverse && editor.disableInvSqLights) || (!inverse && editor.disableRegularLights))
			result.lightFlags.set(F::Disabled);
		const bool frustum = shadowLight && shadowLight->GetIsFrustumLight();
		const bool directional = frustum || (authored && authored->spot) || result.lightFlags.any(F::Spot);
		if (directional) {
			result.lightFlags.set(F::Spot);
			result.lightFlags.reset(F::OmniDirectional);
			input.spot = ObserveSpot(shadowLight, frustum, *light, authored);
		} else {
			result.lightFlags.reset(F::Spot);
			PointLightFlags::SetPointLightTypeFlags(result.lightFlags, source);
		}
		input.cutoff = snapshot.cutoffOverride;
		input.size = snapshot.size;
		input.castsShadow = authored ? authored->castsShadow : shadowLight != nullptr;
		return input;
	}

	ClusteredLighting::NativeLightData Producer::EvaluateLight(const LightInput& input)
	{
		auto result = input.value;
		if (result.lightFlags.any(F::Spot))
			result.nativeSpot = EvaluateSpot(input.spot);
		if (result.lightFlags.any(F::InverseSquare)) {
			result.fade *= 4.0f;
			result.radius = ISLMath::CalculateRadius(result.fade, input.castsShadow, input.cutoff, input.size);
			result.fadeZone = 1.0f / std::min(result.radius, ISLMath::FadeZoneBase);
			result.sizeBias = ISLMath::ScaledUnitsSq * input.size * input.size * 0.5f;
		}
		result.invRadius = result.radius > 0 ? 1.0f / result.radius : 0.0f;
		result.fade *= input.lodDimmer;
		result.fade *= input.placedScale;
		return result;
	}

	ClusteredLighting::NativeLightData Producer::BuildLight(RE::BSLight* source, RE::NiLight* light)
	{
		return EvaluateLight(ObserveLight(source, light, FindMetadata(light)));
	}

	ClusteredLighting::NativeLightData Producer::BuildGeometryLight(RE::BSLight* source, RE::NiLight* light, bool inWorld, bool interior)
	{
		auto value = BuildLight(source, light);
		value.fade *= LitLodDimmer(source, globals::features::dx12Control.ReplacesShadowMaps());
		const bool strict = source->portalStrict || !source->portalGraph;
		placedIntensity.Refresh();
		placedIntensity.Apply(value, placedSettings, source, light, strict, interior);
		if (inWorld)
			Feature::ApplyPointLightColorOverrides(value.color);
		return value;
	}

	std::optional<float> Producer::GetPointLuminance(const RE::NiLight* light, const RE::NiLight* reference, const RE::NiPoint3& target) const
	{
		if (light == reference)
			return 0.0f;
		const auto frame = GetLatest();
		if (!frame)
			return std::nullopt;

		const auto& indices = frame->gameplay ? frame->gameplay->sourceIndices : frame->sourceIndices;
		const auto identity = reinterpret_cast<uintptr_t>(light);
		const auto entry = indices.find(identity);
		if (entry == indices.end())
			return std::nullopt;
		const uint32_t index = entry->second;
		const auto record = GetGameplayEmitter(*frame, index);
		if (!record.source)
			return 0.0f;

		const auto& source = *record.source;
		const auto& emitter = source.light;
		const auto referenceEntry = indices.find(reinterpret_cast<uintptr_t>(reference));
		if (emitter.runtimeIdentity != identity || identity == frame->supplementalLight ||
			(referenceEntry != indices.end() && referenceEntry->second == index))
			return 0.0f;

		return EvaluateEmitterLuminance(source, *record.raster, target, false);
	}

	void Producer::AddSupplementalLuminance(const RE::ShadowSceneNode* node, const RE::NiLight* reference,
		const RE::NiPoint3& target, int& hits, float& luminance) const
	{
		const auto frame = GetLatest();
		if (!frame || frame->sceneIdentity != reinterpret_cast<uintptr_t>(node))
			return;

		const auto& indices = frame->gameplay ? frame->gameplay->sourceIndices : frame->sourceIndices;
		const auto referenceEntry = indices.find(reinterpret_cast<uintptr_t>(reference));
		const size_t count = frame->gameplay ? frame->gameplay->slots.size() : frame->sources.size();
		for (uint32_t index = 0; index < count; ++index) {
			const auto record = GetGameplayEmitter(*frame, index);
			if (!record.source)
				continue;
			const auto& source = *record.source;
			const auto& data = *record.raster;
			const bool particle = !source.particleSources.empty();
			const bool supplemental = source.light.runtimeIdentity ? source.light.runtimeIdentity == frame->supplementalLight :
			                                                         source.prepared || (particle && frame->particleDetectionEnabled);
			if (!supplemental || (referenceEntry != indices.end() && referenceEntry->second == index))
				continue;

			const float contribution = EvaluateEmitterLuminance(source, data, target, particle && !source.prepared);
			if (contribution > 0.0f) {
				luminance += contribution;
				++hits;
			}
		}
	}

	struct Producer::Observation
	{
		struct Live
		{
			uint64_t identity = 0;
			uintptr_t sourceIdentity = 0, parentIdentity = 0;
			uint32_t ownerID = 0, placedID = 0, lastUpdate = 0, lastOwnerUpdate = 0;
			std::optional<AuthoredLight> authored;
			std::array<float, 5> rawValues{};
			bool hidden = true, flickers = false, carried = false;
			float3 position{}, rest{};
			std::optional<float3> placedPosition;
			LightInput input;
			std::vector<const RE::NiNode*> rooms;
		};
		struct Prepared
		{
			DX12::PreparedLight value;
			Policy::AuthoredLight authored;
			float3 color{};
			bool enabled = false, resolved = false;
			uint32_t lastUpdate = 0;
		};
		uint32_t frame = 0, scope = 0, interval = 1, workloadStage = 0;
		double workloadPressure = 0;
		bool rtShadowsOverdrive = false, tracedVisibility = false, perLightVisibility = true;
		std::optional<RE::NiPoint3> playerPosition;
		uintptr_t sceneIdentity = 0;
		uint64_t preparedRevision = 0, settingsRevision = 0, engineEpoch = 0;
		bool particleDetection = false;
		DX12Native::NativeLightSettings settings;
		std::array<RE::NiPoint3, 2> eyes{};
		Policy::EquippedLights equipped;
		std::vector<Live> live;
		std::unordered_map<uint64_t, size_t> liveIndices;
		std::vector<Prepared> prepared;
		std::shared_ptr<const DX12::Grid> residency;
		ParticleLighting::Pipeline::NativeSnapshot particles;
		std::shared_ptr<const std::vector<DX12Native::GlowEmitter>> glowing;
		float glowStrength = 0;
	};

	struct Producer::AsyncState : std::enable_shared_from_this<AsyncState>
	{
		struct Raw
		{
			Source source;
			LightInput input;

			bool Same(const Raw& other) const
			{
				return source.prepared == other.source.prepared && source.flickers == other.source.flickers &&
				       source.carried == other.source.carried &&
				       source.restPosition == other.source.restPosition &&
				       source.light.runtimeIdentity == other.source.light.runtimeIdentity &&
				       DX12Native::SamePreparedShadowLight(source.light, other.source.light) && input.Same(other.input);
			}
		};
		struct Evaluated
		{
			ClusteredLighting::NativeLightData raster{};
			Source source;
			bool valid = false, reused = false;
		};
		struct Cached
		{
			Raw raw;
			Evaluated evaluated;
			uint32_t lastSeen = UINT32_MAX;
		};
		struct StationaryGroup
		{
			uint32_t frame = 0;
			uint64_t members = 0;
			DX12::PreparedLight value;
			uint64_t emitter = 0;
			float sizeBias = 0.0f;
			bool inverseSquare = false, linear = false;
			float3 anchorPosition{};

			/** @brief Gives a light and its raster data the held emission, under the light's current distance fade. */
			void Hold(DX12::PreparedLight& light, ClusteredLighting::NativeLightData& raster, float dimmer) const
			{
				DX12Native::FullShadowDetail::HoldFlickerEmission(light, value, dimmer);
				raster.lightFlags.set(inverseSquare, F::InverseSquare);
				raster.lightFlags.set(linear, F::Linear);
				raster.sizeBias = sizeBias;
			}
		};

		explicit AsyncState(std::shared_ptr<DX12::TaskScheduler> executor, uint32_t scopeID, uintptr_t sceneID) :
			scheduler(std::move(executor)), scope(scopeID), sceneIdentity(sceneID) {}
		std::shared_ptr<DX12::TaskScheduler> scheduler;
		const uint32_t scope;
		const uintptr_t sceneIdentity;
		std::mutex mutex;
		bool scheduled = false;
		std::atomic<bool> closing{ false };
		std::shared_ptr<Observation> pending;
		std::atomic<std::shared_ptr<const Frame>> ready;
		std::unordered_map<uint64_t, Cached> live, prepared;
		std::shared_ptr<const SpatialPolicy::Publication> spatial;
		std::unordered_map<uint64_t, StationaryGroup> stationary, stationarySingles;
		std::shared_ptr<const Frame> previous;
		uint32_t lastFrame = UINT32_MAX;
		uint64_t groupingPublications = 0;

		void TrySchedule();
		void Complete(std::shared_ptr<Frame> result);
		void Close()
		{
			std::scoped_lock lock(mutex);
			closing.store(true, std::memory_order_release);
			pending.reset();
			ready.store(nullptr, std::memory_order_release);
		}
	};

	struct Producer::Work : std::enable_shared_from_this<Work>
	{
		using Raw = AsyncState::Raw;
		using Evaluated = AsyncState::Evaluated;
		using Lane = DX12::TaskLane;
		struct Group
		{
			size_t anchor;
			const std::vector<size_t>* members;
			bool moveOrigin;
			uint64_t stationaryKey = 0;
			AsyncState::StationaryGroup stationary{};
		};

		std::shared_ptr<AsyncState> owner;
		std::shared_ptr<Observation> observation;
		std::shared_ptr<Frame> frame = std::make_shared<Frame>();
		std::vector<Raw> inputs;
		std::vector<Evaluated> evaluated;
		std::vector<size_t> representative, prepared, runtime;
		std::vector<uint64_t> originalIdentities;
		size_t firstPersonIndex = SIZE_MAX, thirdPersonIndex = SIZE_MAX, equippedIndex = SIZE_MAX;
		std::vector<Group> groups;
		std::unique_ptr<SpatialPolicy::ParallelGrouping> groupingWork;
		std::atomic<size_t> remaining{ 0 };
		std::atomic<bool> failed{ false };
		DX12Native::NativeLightSettings settings;
		uint32_t capacity = ClusteredLighting::kMaxLights;

		Work(std::shared_ptr<AsyncState> state, std::shared_ptr<Observation> input) :
			owner(std::move(state)), observation(std::move(input)), settings(observation->settings) {}

		bool Canceled() const
		{
			return owner->closing.load(std::memory_order_acquire) || globals::game::quitGame;
		}

		void Cancel()
		{
			owner->scheduler->RecordCancellation(Lane::LightCollection);
			owner->Complete(nullptr);
		}

		template <class Function>
		bool Schedule(Lane lane, Function fn)
		{
			try {
				return owner->scheduler->TrySubmit(lane, [self = shared_from_this(), fn] {
					if (self->Canceled()) {
						self->Cancel();
						return;
					}
					try {
						fn(*self);
					} catch (...) {
						self->Cancel();
						logger::warn("[NativeLLF] Native inventory continuation failed");
					}
				});
			} catch (...) {
				return false;
			}
		}

		template <class Function, class Next>
		void Parallel(Lane lane, size_t count, size_t grain, Function fn, Next next)
		{
			if (!count) {
				if (!Schedule(lane, next))
					Cancel();
				return;
			}
			const size_t jobs = std::min<size_t>(owner->scheduler->Capacity(), (count + grain - 1) / grain);
			failed.store(false, std::memory_order_relaxed);
			remaining.store(jobs + 1, std::memory_order_relaxed);
			const auto self = shared_from_this();
			const auto done = [self, lane, next] {
				if (self->remaining.fetch_sub(1, std::memory_order_acq_rel) != 1)
					return;
				if (self->Canceled() || self->failed.load(std::memory_order_relaxed) || !self->Schedule(lane, next))
					self->Cancel();
			};
			for (size_t job = 0; job < jobs; ++job) {
				const size_t first = count * job / jobs, rangeEnd = count * (job + 1) / jobs;
				const auto task = [self, first, rangeEnd, fn, done] {
					try {
						if (!self->Canceled())
							fn(*self, first, rangeEnd);
					} catch (...) {
						self->failed.store(true, std::memory_order_relaxed);
					}
					done();
				};
				bool queued = false;
				try {
					queued = owner->scheduler->TrySubmit(lane, task);
				} catch (...) {}
				if (!queued)
					task();
			}
			done();
		}

		void Begin()
		{
			ZoneScopedN("NativeLLF::Collection");
			auto& input = *observation;
			frame->frame = input.frame;
			frame->scope = input.scope;
			frame->sceneIdentity = input.sceneIdentity;
			frame->particleDetectionEnabled = input.particleDetection;
			frame->settings = input.settings;
			frame->rtShadowsOverdrive = input.rtShadowsOverdrive;
			frame->settingsRevision = input.settingsRevision;
			frame->workloadStage = input.workloadStage;

			std::unordered_map<uint32_t, const Observation::Prepared*> anchors;
			anchors.reserve(input.prepared.size());
			for (const auto& entry : input.prepared)
				if (entry.value.referenceID)
					anchors.try_emplace(entry.value.referenceID, &entry);

			std::unordered_set<uint32_t> livePlaced;
			inputs.reserve(input.live.size() + input.prepared.size());
			for (auto& observed : input.live) {
				frame->sourceIndices.try_emplace(observed.identity, UINT32_MAX);
				if (observed.placedID)
					livePlaced.insert(observed.placedID);
				if (observed.hidden)
					continue;
				Raw raw;
				raw.input = observed.input;
				auto& source = raw.source;
				source.light.referenceID = observed.placedID ? observed.placedID : observed.ownerID;
				source.light.runtimeIdentity = observed.identity;
				source.light.position = observed.position;
				source.restPosition = observed.rest;
				source.flickers = observed.flickers;
				source.carried = observed.carried;
				if (const auto found = anchors.find(observed.placedID); found != anchors.end()) {
					source.prepared = true;
					source.restPosition = observed.placedPosition.value_or(found->second->value.position);
				}
				auto& raster = raw.input.value;
				bool mappedRoom = false;
				for (const auto* room : observed.rooms) {
					if (!room)
						continue;
					auto found = frame->roomIndices.find(room);
					if (found == frame->roomIndices.end()) {
						if (frame->roomIndices.size() >= sizeof(raster.roomFlags) * CHAR_BIT)
							continue;
						found = frame->roomIndices.emplace(room, uint8_t(frame->roomIndices.size())).first;
					}
					raster.roomFlags.SetBit(found->second, 1);
					mappedRoom = true;
				}
				if (!mappedRoom && raster.lightFlags.any(F::PortalStrict))
					continue;
				SetWorldPosition(raster, observed.position);
				if (observed.identity == input.equipped.first)
					firstPersonIndex = inputs.size();
				if (observed.identity == input.equipped.third)
					thirdPersonIndex = inputs.size();
				inputs.push_back(std::move(raw));
			}
			for (const auto& observed : input.prepared) {
				const auto& light = observed.value;
				if (!light.referenceID || !observed.enabled || observed.authored.spot || livePlaced.contains(light.referenceID))
					continue;
				if (observed.authored.portalStrict)
					continue;
				if (!livePlaced.insert(light.referenceID).second)
					continue;
				Raw raw;
				raw.source.prepared = true;
				raw.source.light = light;
				raw.source.restPosition = light.position;
				raw.source.flickers = observed.authored.flickers;
				auto& value = raw.input.value;
				value.color = observed.color;
				value.radius = light.radius;
				value.fade = light.fade;
				value.lightFlags.set(F::OmniDirectional);
				if (observed.authored.linear)
					value.lightFlags.set(F::Linear);
				if (observed.authored.inverseSquare)
					value.lightFlags.set(F::InverseSquare);
				raw.input.cutoff = observed.authored.cutoff;
				raw.input.size = observed.authored.size;
				raw.input.castsShadow = observed.authored.castsShadow;
				SetWorldPosition(value, light.position);
				inputs.push_back(std::move(raw));
			}

			evaluated.resize(inputs.size());
			Parallel(Lane::LightCollection, inputs.size(), 64, [](Work& job, size_t first, size_t rangeEnd) { job.Evaluate(first, rangeEnd); }, [](Work& job) { job.CommitCollection(); });
		}

		void Evaluate(size_t first, size_t rangeEnd)
		{
			ZoneScopedN("NativeLLF::EvaluateInputs");
			for (size_t i = first; i < rangeEnd && !Canceled(); ++i) {
				const auto& raw = inputs[i];
				const bool live = raw.source.light.runtimeIdentity != 0;
				const auto& cache = live ? std::as_const(owner->live) : std::as_const(owner->prepared);
				const auto key = live ? raw.source.light.runtimeIdentity : raw.source.light.referenceID;
				auto& result = evaluated[i];
				if (const auto found = cache.find(key); found != cache.end() && found->second.raw.Same(raw)) {
					result = found->second.evaluated;
					result.reused = true;
					continue;
				}
				result.source = raw.source;
				result.source.authoredShadowCaster = raw.input.castsShadow;
				result.source.dimmer = raw.input.lodDimmer * raw.input.placedScale;
				result.raster = EvaluateLight(raw.input);
				auto& light = result.source.light;
				ReadRaster(light, result.raster);
				result.source.spot = result.raster.lightFlags.any(F::Spot);
				result.source.projectionValid = light.nativeSpot.w > 0.0f;
				result.valid = Valid(result.raster) && (!result.source.spot || result.source.projectionValid);
			}
		}

		void CommitCollection()
		{
			ZoneScopedN("NativeLLF::InventoryCommit");
			owner->live.reserve(inputs.size());
			owner->prepared.reserve(observation->prepared.size());
			frame->sources.reserve(inputs.size());
			frame->raster.reserve(inputs.size());
			const auto& equipped = observation->equipped;
			const auto selectedLight = equipped.Select(firstPersonIndex < evaluated.size() && evaluated[firstPersonIndex].valid,
				thirdPersonIndex < evaluated.size() && evaluated[thirdPersonIndex].valid);
			if (equipped.supplemental && selectedLight == equipped.first)
				frame->supplementalLight = selectedLight;
			for (size_t i = 0; i < inputs.size(); ++i) {
				auto& raw = inputs[i];
				auto& value = evaluated[i];
				const bool live = raw.source.light.runtimeIdentity != 0;
				const auto key = live ? raw.source.light.runtimeIdentity : raw.source.light.referenceID;
				auto& cache = live ? owner->live : owner->prepared;
				if (value.reused) {
					++frame->reusedInputs;
					cache.at(key).lastSeen = observation->frame;
				} else {
					++frame->changedInputs;
					cache.insert_or_assign(key, AsyncState::Cached{ std::move(raw), value, observation->frame });
				}
				if (value.valid) {
					if (live && equipped.Contains(key)) {
						if (key != selectedLight)
							continue;
						equippedIndex = frame->sources.size();
					}
					frame->sources.push_back(value.source);
					frame->raster.push_back(value.raster);
				}
			}
			const auto missing = [&](const auto& entry) { return entry.second.lastSeen != observation->frame; };
			std::erase_if(owner->live, missing);
			std::erase_if(owner->prepared, missing);
			inputs.clear();
			evaluated.clear();

			std::unordered_map<uint32_t, size_t> liveAnchors;
			for (size_t i = 0; i < frame->sources.size(); ++i) {
				auto& source = frame->sources[i];
				if (!source.prepared || !source.light.runtimeIdentity)
					continue;
				const auto [found, inserted] = liveAnchors.try_emplace(source.light.referenceID, i);
				if (inserted)
					continue;
				auto& prior = frame->sources[found->second];
				using DX12Native::FullShadowDetail::DistanceSquared;
				const auto distance = DistanceSquared(source.light.position, source.restPosition);
				const auto previousDistance = DistanceSquared(prior.light.position, prior.restPosition);
				if (distance < previousDistance || (distance == previousDistance && source.light.runtimeIdentity < prior.light.runtimeIdentity)) {
					prior.prepared = false;
					found->second = i;
				} else {
					source.prepared = false;
				}
			}

			std::vector<std::vector<uint32_t>> provenance;
			const auto particles = ParticleLighting::Pipeline::ExpandNative(observation->particles, &provenance);
			for (size_t particleIndex = 0; particleIndex < particles.size(); ++particleIndex) {
				ClusteredLighting::NativeLightData particle{ particles[particleIndex] };
				particle.lightFlags.reset(F::Particle);
				particle.lightFlags.reset(F::Simple);
				particle.lightFlags.set(F::OmniDirectional);
				if (!Valid(particle))
					continue;
				Source record{};
				record.particleSources = std::move(provenance[particleIndex]);
				record.light.position = particle.positionWS[0].data;
				record.restPosition = record.light.position;
				record.light.color = particle.color;
				record.light.fade = particle.fade;
				record.light.radius = particle.radius;
				record.light.flags = particle.lightFlags.underlying();
				frame->sources.push_back(std::move(record));
				frame->raster.push_back(particle);
			}
			observation->particles.emitters.clear();
			if (!Schedule(Lane::Grouping, [](Work& job) { job.BeginGrouping(); }))
				Cancel();
		}

		void BeginGrouping()
		{
			ZoneScopedN("NativeLLF::BuildGrouping");
			if ((owner->spatial && owner->spatial->signature.settings != settings) ||
				(owner->previous && owner->previous->settingsRevision != frame->settingsRevision)) {
				owner->stationary.clear();
				owner->stationarySingles.clear();
			}
			frame->inputCount = uint32_t(frame->sources.size());
			representative.resize(frame->sources.size());
			std::iota(representative.begin(), representative.end(), size_t{ 0 });
			originalIdentities.reserve(frame->sources.size());
			for (size_t i = 0; i < frame->sources.size(); ++i) {
				auto& source = frame->sources[i];
				originalIdentities.push_back(source.light.runtimeIdentity);
				(source.prepared ? prepared : runtime).push_back(i);
			}
			if ((settings.unify || settings.exclude) && !runtime.empty()) {
				SpatialPolicy::Signature signature;
				signature.scope = frame->scope;
				signature.revision = observation->preparedRevision;
				signature.frame = frame->frame;
				signature.settings = settings;
				const auto fill = [&](auto& target, const auto& indices) {
					target.reserve(indices.size());
					for (size_t i : indices) {
						const auto& source = frame->sources[i];
						const auto& light = source.light;
						const auto& p = source.flickers || source.prepared ? source.restPosition : light.position;
						target.push_back({ { p.x, p.y, p.z }, light.referenceID,
							light.runtimeIdentity, source.spot, source.carried });
						auto& rooms = target.back().rooms;
						static_assert(sizeof(rooms) == sizeof(frame->raster[i].roomFlags));
						std::memcpy(rooms.data(), &frame->raster[i].roomFlags, sizeof(rooms));
					}
				};
				const auto order = [&](size_t i) {
					const auto& light = frame->sources[i].light;
					return std::tuple{ light.runtimeIdentity == 0, light.referenceID, light.runtimeIdentity };
				};
				std::stable_sort(prepared.begin(), prepared.end(), [&](size_t a, size_t b) { return order(a) < order(b); });
				std::stable_sort(runtime.begin(), runtime.end(), [&](size_t a, size_t b) { return order(a) < order(b); });
				fill(signature.prepared, prepared);
				fill(signature.runtime, runtime);
				if (!owner->spatial || !SpatialPolicy::CanReuseGrouping(owner->spatial->signature, signature, observation->interval)) {
					groupingWork = std::make_unique<SpatialPolicy::ParallelGrouping>(std::move(signature),
						std::min<size_t>(owner->scheduler->Capacity(), std::max<size_t>(1, (runtime.size() + 63) / 64)));
					Parallel(Lane::Grouping, 2, 1, [](Work& job, size_t first, size_t end) {
							for (size_t i = first; i < end; ++i)
								job.groupingWork->BuildIndex(i); }, [](Work& job) { job.FindPreparedAnchors(); });
					return;
				}
			} else {
				owner->spatial.reset();
			}
			ReduceGroups();
		}

		void FindPreparedAnchors()
		{
			Parallel(Lane::Grouping, runtime.size(), 64, [](Work& job, size_t first, size_t end) { job.groupingWork->FindAnchors(first, end); }, [](Work& job) { job.DiscoverRuntimeGroups(); });
		}

		void DiscoverRuntimeGroups()
		{
			Parallel(Lane::Grouping, groupingWork->forests.size(), 1, [](Work& job, size_t first, size_t end) {
					for (size_t i = first; i < end; ++i)
						job.groupingWork->Discover(i); }, [](Work& job) {
					job.groupingWork->Finish();
					job.owner->spatial = std::move(job.groupingWork->publication);
					job.groupingWork.reset();
					++job.owner->groupingPublications;
					job.ReduceGroups(); });
		}

		void ReduceGroups()
		{
			if (owner->spatial) {
				const auto& grouping = owner->spatial->grouping;
				for (size_t i = 0; i < grouping.preparedRuntime.size(); ++i) {
					const auto& members = grouping.preparedRuntime[i];
					frame->excludedCount += uint32_t(members.size());
					if (!members.empty())
						groups.push_back({ prepared[i], &members, false });
				}
				for (const auto& members : grouping.runtimeGroups) {
					if (members.size() < 2)
						continue;
					frame->unifiedCount += uint32_t(members.size() - 1);
					groups.push_back({ runtime[members.front()], &members, true });
				}
			}
			Parallel(Lane::Grouping, groups.size(), 16, [](Work& job, size_t first, size_t rangeEnd) {
					for (size_t i = first; i < rangeEnd && !job.Canceled(); ++i)
						job.Merge(job.groups[i]); }, [](Work& job) { job.Finalize(); });
		}

		void Merge(Group& job)
		{
			ZoneScopedN("NativeLLF::ReduceGroup");
			const size_t anchor = job.anchor;
			const auto& members = *job.members;
			const bool moveOrigin = job.moveOrigin;
			auto& source = frame->sources[anchor];
			auto& light = source.light;
			auto& raster = frame->raster[anchor];
			DX12Native::FullShadowDetail::PeakEmission peak;
			DX12Native::FullShadowDetail::WeightedCentre centre;
			bool stationary = source.flickers;
			bool hasAuthored = false;
			std::unordered_set<uint32_t> particleMembers;
			uint64_t membership = 0;
			uint64_t runtimeGroupKey = 0;
			const auto identity = [&](size_t index) {
				const auto& value = frame->sources[index].light;
				return value.runtimeIdentity ? value.runtimeIdentity : uint64_t(value.referenceID);
			};
			const auto add = [&](size_t index) {
				const auto& member = frame->sources[index];
				const auto& value = member.light;
				hasAuthored |= member.authoredShadowCaster;
				particleMembers.insert(member.particleSources.begin(), member.particleSources.end());
				const double weight = peak.Consider(value.color, value.fade, index);
				centre.Add(DX12Native::FullShadowDetail::GroupPosition(member), weight);
				stationary |= member.flickers;
				source.carried |= member.carried;
				const uint64_t id = identity(index);
				if (id)
					membership ^= id + 0x9e3779b97f4a7c15ull + (membership << 6) + (membership >> 2);
				if (value.runtimeIdentity && (!runtimeGroupKey || value.runtimeIdentity < runtimeGroupKey))
					runtimeGroupKey = value.runtimeIdentity;
				if (moveOrigin) {
					light.radius = std::max(light.radius, value.radius);
					light.emitterRadius = std::max(light.emitterRadius, value.emitterRadius);
				}
			};
			add(anchor);
			uint32_t count = 1;
			for (size_t ordinal : members) {
				const size_t index = runtime[ordinal];
				if (index == anchor)
					continue;
				add(index);
				representative[index] = anchor;
				++count;
			}
			if (count == 1)
				return;
			light.unifiedCount = count;
			source.authoredShadowCaster = hasAuthored;
			source.particleSources.assign(particleMembers.begin(), particleMembers.end());
			std::ranges::sort(source.particleSources);
			const uint64_t key = source.prepared && light.referenceID ?
			                         (1ull << 63) | light.referenceID :
			                         runtimeGroupKey;
			const AsyncState::StationaryGroup* frozen = nullptr;
			if (stationary && key) {
				const auto& frozenGroups = std::as_const(owner->stationary);
				if (const auto found = frozenGroups.find(key); found != frozenGroups.end() &&
															   found->second.frame == owner->lastFrame && found->second.members == membership &&
															   (!source.prepared || found->second.anchorPosition == source.restPosition))
					frozen = &found->second;
			}
			bool held = false;
			float dimmer = frame->sources[peak.source].dimmer;
			if (frozen) {
				using DX12Native::FullShadowDetail::HoldPeak;
				auto kept = peak;
				const auto read = [&](size_t index) {
					const auto& value = frame->sources[index].light;
					return std::tuple{ identity(index), value.color, value.fade };
				};
				if (frozen->emitter && !HoldPeak(kept, frozen->emitter, std::array{ anchor }, read))
					HoldPeak(kept, frozen->emitter, members | std::views::transform([&](size_t ordinal) { return runtime[ordinal]; }), read);
				const float keptDimmer = frozen->emitter ? frame->sources[kept.source].dimmer : Source{}.dimmer;
				held = DX12Native::FullShadowDetail::CoversFlicker(frozen->value, keptDimmer, peak.strength);
				if (held) {
					peak = kept;
					dimmer = keptDimmer;
				}
			}
			peak.Apply(light);
			const auto& emitter = frame->raster[peak.source];
			for (const auto flag : { F::InverseSquare, F::Linear, F::NoWater })
				raster.lightFlags.set(emitter.lightFlags.any(flag), flag);
			raster.sizeBias = emitter.sizeBias;
			if (moveOrigin)
				centre.Apply(light.position);
			if (!moveOrigin)
				DX12Native::FullShadowDetail::PlaceAtWinner(frame->sources[peak.source], light);

			if (frozen && (moveOrigin || held))
				light.position = frozen->value.position;
			if (held)
				frozen->Hold(light, raster, dimmer);
			if (stationary && key) {
				job.stationaryKey = key;
				job.stationary = { frame->frame, membership, light, held ? frozen->emitter : identity(peak.source),
					raster.sizeBias, raster.lightFlags.any(F::InverseSquare), raster.lightFlags.any(F::Linear), source.restPosition };
				job.stationary.value.fade = held ? frozen->value.fade : light.fade / dimmer;
			}
			raster.color = light.color;
			raster.fade = light.fade;
			raster.radius = light.radius;
			raster.invRadius = 1.0f / light.radius;
			if (raster.lightFlags.any(F::InverseSquare))
				raster.fadeZone = 1.0f / std::min(light.radius, ISLMath::FadeZoneBase);
			light.flags = raster.lightFlags.underlying();
			SetWorldPosition(raster, light.position);
		}

		void AdmitVisualLights()
		{
			if (observation->workloadPressure <= 1.0 || !observation->playerPosition)
				return;
			const auto& player = *observation->playerPosition;
			struct Candidate
			{
				size_t index;
				double distanceBucket;
				uint64_t identity;
			};
			std::vector<Candidate> eligible;
			eligible.reserve(frame->sources.size());
			for (size_t i = 0; i < frame->sources.size(); ++i) {
				const auto& source = frame->sources[i];
				const auto& light = source.light;
				if (source.carried)
					continue;
				const double distance = DX12::LightInfluenceDistance(double(light.position.x) - player.x,
					double(light.position.y) - player.y, double(light.position.z) - player.z,
					std::max(double(light.radius), double(frame->raster[i].radius)));
				if (distance < DX12::kDistantLightUnits)
					continue;
				const uint64_t identity = light.runtimeIdentity ? light.runtimeIdentity : uint64_t(light.referenceID);
				eligible.push_back({ i, std::floor(distance / 128.0), identity });
			}
			frame->adaptiveEligible = uint32_t(eligible.size());
			const auto count = DX12::AppliedLightExclusionCount(observation->workloadPressure, eligible.size());
			if (!count)
				return;
			if (count < eligible.size())
				std::ranges::sort(eligible, [](const Candidate& a, const Candidate& b) {
					return std::tuple{ a.distanceBucket, a.identity, a.index } > std::tuple{ b.distanceBucket, b.identity, b.index };
				});
			std::vector<bool> excluded(frame->sources.size(), false);
			for (size_t i = 0; i < count; ++i)
				excluded[eligible[i].index] = true;
			auto gameplay = std::make_shared<GameplayInventory>();
			auto sources = std::move(frame->sources);
			auto raster = std::move(frame->raster);
			gameplay->sourceIndices = std::move(frame->sourceIndices);
			gameplay->slots.resize(sources.size());
			gameplay->sources.reserve(count);
			gameplay->raster.reserve(count);
			frame->sources.clear();
			frame->raster.clear();
			frame->sourceIndices.clear();
			frame->sources.reserve(sources.size() - count);
			frame->raster.reserve(raster.size() - count);
			frame->sourceIndices.reserve(gameplay->sourceIndices.size());
			frame->preparedCount = frame->particleCount = 0;
			for (size_t i = 0; i < sources.size(); ++i) {
				auto& source = sources[i];
				if (excluded[i]) {
					if (source.prepared && !source.light.runtimeIdentity && source.light.referenceID)
						frame->adaptiveExcludedPrepared.insert(source.light.referenceID);
					gameplay->slots[i] = { uint32_t(gameplay->sources.size()), true };
					gameplay->sources.push_back(std::move(source));
					gameplay->raster.push_back(raster[i]);
					continue;
				}
				gameplay->slots[i] = { uint32_t(frame->sources.size()), false };
				frame->preparedCount += source.prepared ? 1u : 0u;
				frame->particleCount += !source.particleSources.empty() ? 1u : 0u;
				frame->sources.push_back(std::move(source));
				frame->raster.push_back(raster[i]);
			}
			for (const auto& [identity, index] : gameplay->sourceIndices)
				frame->sourceIndices.emplace(identity, index < gameplay->slots.size() && !gameplay->slots[index].excluded ?
														   gameplay->slots[index].index :
														   UINT32_MAX);
			frame->gameplay = std::move(gameplay);
			frame->adaptiveExcluded = uint32_t(count);
		}

		// Glowing surfaces come last so that they never displace a placed lamp.
		void AppendGlowingSurfaces(std::vector<Source>& sources, std::vector<ClusteredLighting::NativeLightData>& outputRaster)
		{
			if (!observation->glowing || !observation->playerPosition)
				return;
			std::vector<float3> lamps;
			lamps.reserve(sources.size());
			for (const auto& source : sources)
				if (!source.carried && source.particleSources.empty())
					lamps.push_back(source.flickers ? source.restPosition : source.light.position);
			const auto& emitters = *observation->glowing;
			const auto& player = *observation->playerPosition;
			for (const auto index : DX12Native::SelectGlowEmitters(emitters, lamps, { player.x, player.y, player.z }, observation->glowStrength)) {
				if (sources.size() >= ClusteredLighting::kMaxLights)
					break;
				const auto& emitter = emitters[index];
				auto& value = outputRaster.emplace_back();
				value.color = DX12Native::GlowLampColor(emitter);
				value.fade = DX12Native::GlowFade(emitter, observation->glowStrength);
				value.radius = DX12Native::GlowReach(value.fade);
				value.invRadius = 1.0f / value.radius;
				value.fadeZone = 1.0f / std::min(value.radius, ISLMath::FadeZoneBase);
				value.lightFlags.set(F::OmniDirectional, F::InverseSquare);
				value.sizeBias = emitter.radius * emitter.radius;
				value.nativeSpot = { emitter.normal.x, emitter.normal.y, emitter.normal.z, DX12Native::kDirectGlowCone };
				Source source{};
				source.light.position = source.restPosition = emitter.position;
				source.authoredShadowCaster = true;
				source.carried = emitter.moving;
				ReadRaster(source.light, value);
				SetWorldPosition(value, emitter.position);
				sources.push_back(std::move(source));
			}
		}

		void Finalize()
		{
			ZoneScopedN("NativeLLF::PackPublication");
			for (const auto& group : groups)
				if (group.stationaryKey)
					owner->stationary.insert_or_assign(group.stationaryKey, group.stationary);
			std::erase_if(owner->stationary, [&](const auto& entry) {
				return entry.second.frame != frame->frame;
			});
			for (size_t i = 0; i < frame->sources.size(); ++i) {
				auto& source = frame->sources[i];
				auto& light = source.light;
				if (representative[i] != i || !source.flickers || light.unifiedCount != 1u)
					continue;
				const uint64_t key = source.prepared && light.referenceID ?
				                         (1ull << 63) | light.referenceID :
				                         light.runtimeIdentity;
				if (!key)
					continue;
				auto& raster = frame->raster[i];
				light.position = source.restPosition;
				auto steady = light;
				steady.fade = light.fade / source.dimmer;
				const auto found = owner->stationarySingles.find(key);
				if (found != owner->stationarySingles.end() &&
					found->second.frame == owner->lastFrame &&
					DX12Native::FullShadowDetail::CoversFlicker(found->second.value, source.dimmer,
						DX12Native::FullShadowDetail::PeakEmission{}.Consider(light))) {
					const auto& held = found->second;
					steady = held.value;
					steady.position = light.position;
					held.Hold(light, raster, source.dimmer);
				}
				raster.color = light.color;
				raster.fade = light.fade;
				raster.radius = light.radius;
				raster.invRadius = 1.0f / light.radius;
				if (raster.lightFlags.any(F::InverseSquare))
					raster.fadeZone = 1.0f / std::min(light.radius, ISLMath::FadeZoneBase);
				light.flags = raster.lightFlags.underlying();
				SetWorldPosition(raster, light.position);
				owner->stationarySingles.insert_or_assign(key, AsyncState::StationaryGroup{
																   frame->frame, 0, steady, light.runtimeIdentity, raster.sizeBias,
																   raster.lightFlags.any(F::InverseSquare), raster.lightFlags.any(F::Linear) });
			}
			std::erase_if(owner->stationarySingles, [&](const auto& entry) {
				return entry.second.frame != frame->frame;
			});
			std::vector<Source> sources;
			std::vector<ClusteredLighting::NativeLightData> outputRaster;
			sources.reserve(frame->sources.size());
			outputRaster.reserve(frame->raster.size());
			std::vector<uint32_t> outputIndex(frame->sources.size(), UINT32_MAX);
			frame->particleCount = 0;
			std::vector<bool> beyond(frame->sources.size(), false);
			if (frame->sources.size() > capacity) {
				std::vector<std::pair<double, size_t>> ranked;
				for (size_t i = 0; i < frame->sources.size(); ++i) {
					if (representative[i] != i)
						continue;
					const auto& light = frame->sources[i].light;
					double distance = i == equippedIndex ? -1.0 : 0.0;
					if (const auto& player = observation->playerPosition; player && i != equippedIndex)
						distance = DX12::LightInfluenceDistance(double(light.position.x) - player->x,
							double(light.position.y) - player->y, double(light.position.z) - player->z, light.radius);
					ranked.emplace_back(distance, i);
				}
				for (const size_t i : DX12::LightsBeyondCapacity(std::move(ranked), capacity)) {
					beyond[i] = true;
					++frame->overflowCount;
				}
			}
			const auto append = [&](const auto& indices) {
				for (size_t i : indices) {
					if (representative[i] != i || beyond[i])
						continue;
					outputIndex[i] = uint32_t(sources.size());
					if (!frame->sources[i].particleSources.empty())
						++frame->particleCount;
					sources.push_back(std::move(frame->sources[i]));
					outputRaster.push_back(frame->raster[i]);
				}
			};
			append(prepared);
			frame->preparedCount = uint32_t(sources.size());
			append(runtime);
			AppendGlowingSurfaces(sources, outputRaster);
			for (size_t i = 0; i < representative.size(); ++i)
				if (originalIdentities[i] && representative[i] != SIZE_MAX)
					frame->sourceIndices.insert_or_assign(originalIdentities[i], outputIndex[representative[i]]);
			if (equippedIndex != SIZE_MAX) {
				const auto& equipped = observation->equipped;
				for (const auto id : { equipped.first, equipped.third })
					if (id)
						frame->sourceIndices.insert_or_assign(id, outputIndex[equippedIndex]);
			}
			frame->sources = std::move(sources);
			frame->raster = std::move(outputRaster);
			AdmitVisualLights();
			frame->groupingPublications = owner->groupingPublications;
			frame->backgroundGroupingPublications = owner->groupingPublications;
			if (!observation->perLightVisibility) {
				for (size_t i = 0; i < frame->sources.size(); ++i) {
					auto& light = frame->sources[i].light;
					light.nativeShadowEligible = false;
					SetWorldPosition(frame->raster[i], light.position);
				}
				PublishPackedInventory();
				return;
			}
			const auto policy = DX12Native::ExecutionPolicy(frame->rtShadowsOverdrive);
			const auto& grid = observation->residency;
			auto tiles = std::make_shared<std::vector<DX12::SubcellKey>>();
			if (grid) {
				for (const auto& tile : grid->resident)
					if (tile && !tile->shapes.empty())
						tiles->push_back(tile->key);
				for (const auto& observed : grid->runtimeShapes)
					if (observed.shape && !std::ranges::contains(*tiles, observed.tile))
						tiles->push_back(observed.tile);
			}
			Parallel(Lane::LightCollection, frame->sources.size(), 64, [tiles, policy](Work& job, size_t first, size_t end) {
					const auto& player = job.observation->playerPosition;
					const auto& grid = job.observation->residency;
					for (size_t i = first; i < end; ++i) {
						auto& source = job.frame->sources[i];
						auto& light = source.light;
						auto& raster = job.frame->raster[i];
						const double reach = double(light.radius) * policy.reach;
						source.activeGridShadowCaster = !grid || tiles->empty() || grid->wholeCell ||
							std::ranges::any_of(*tiles, [&](const auto& tile) {
								return tile.scope == job.frame->scope && DX12Native::ShadowInfluenceIntersectsTile(
									light.position.x, light.position.y, reach, double(tile.x), double(tile.y), grid->size);
							});
						if (player) {
							const double dx = double(player->x) - light.position.x;
							const double dy = double(player->y) - light.position.y;
							const double dz = double(player->z) - light.position.z;
							source.proximityShadowCaster = DX12Native::ProximityShadowEligible(dx * dx + dy * dy + dz * dz, light.radius, policy);
						}
						light.nativeShadowEligible = !job.observation->tracedVisibility && policy.Admit(source.authoredShadowCaster, source.activeGridShadowCaster, source.proximityShadowCaster);
						SetWorldPosition(raster, light.position);
						} }, [](Work& job) { job.PublishPackedInventory(); });
		}

		void PublishPackedInventory()
		{
			ZoneScopedN("NativeLLF::AssignVisibilitySlots");
			const auto& previous = owner->previous;
#ifdef TRACY_ENABLE
			const auto proximityCount = std::ranges::count_if(frame->sources, [](const Source& source) {
				return source.proximityShadowCaster;
			});
			TracyPlot("NativeLLF.proximityShadowcasters", int64_t(proximityCount));
#endif
			uint32_t residentStaticCount = 0;
			if (observation->perLightVisibility) {
				frame->shadowLights.reserve(frame->sources.size());
				frame->shadowEmitters.reserve(frame->sources.size());
			}
			for (uint32_t i = 0; i < frame->sources.size(); ++i) {
				const auto& source = frame->sources[i];
				const auto& light = source.light;
				auto& raster = frame->raster[i];
				raster.nativeSourceIndex = i;
				raster.nativeShadow = DX12Native::kNoLightShadow;
				if (source.authoredShadowCaster) {
					if (light.unifiedCount > 1u)
						++frame->inheritedShadowCount;
					else
						++frame->authoredShadowCount;
				} else if (light.nativeShadowEligible) {
					++frame->promotedShadowCount;
				}
				const bool surfaceEligible = light.nativeShadowEligible;
				const bool activeShadow = surfaceEligible && (!source.spot || source.projectionValid);
				if (activeShadow) {
					raster.nativeShadow = uint32_t(frame->shadowLights.size());
					frame->shadowLights.push_back(light);
					frame->shadowLights.back().nativeShadowEligible = true;
					if (source.activeGridShadowCaster)
						++residentStaticCount;
					if (source.prepared)
						++frame->preparedShadowCount;
				} else if (surfaceEligible) {
					++frame->invalidShadowProjectionCount;
				}
				if (raster.nativeShadow != DX12Native::kNoLightShadow) {
					auto packed = DX12Native::PackNativeLight(frame->shadowLights.back());
					packed[3][3] = std::bit_cast<float>(i);
					packed[1][2] = source.proximityShadowCaster ? 1.0f : 0.0f;
					frame->shadowEmitters.push_back(packed);
				}
			}
			const uint32_t shadowCount = DX12Native::ShadowVisibilityCount(uint32_t(std::min(frame->shadowEmitters.size(), size_t(DX12::kMaxPreparedLights))));
			bool validMapping = true;
			uint32_t previousSource = 0;
			for (uint32_t i = 0; i < shadowCount; ++i) {
				const uint32_t source = std::bit_cast<uint32_t>(frame->shadowEmitters[i][3][3]);
				if (source >= DX12Native::kClusterLightLimit || (i != 0 && source <= previousSource)) {
					validMapping = false;
					break;
				}
				frame->shadowSourceWords[source >> 5u][0] |= 1u << (source & 31u);
				previousSource = source;
			}
			uint32_t prefix = 0;
			for (auto& word : frame->shadowSourceWords) {
				word[1] = prefix;
				prefix += uint32_t(std::popcount(word[0]));
			}
			frame->shadowClusterMappingValid = validMapping && prefix == shadowCount;
			TracyPlot("NativeLLF.residentStaticShadowcasters", int64_t(residentStaticCount));
			frame->revision = publicationSerial.fetch_add(1, std::memory_order_relaxed) + 1;
			{
				using namespace DX12Native::WorldClusters;
				std::vector<Sphere> observed;
				observed.reserve(frame->sources.size());
				for (size_t i = 0; i < frame->sources.size(); ++i) {
					const auto& p = frame->sources[i].light.position;
					const bool admitted = frame->raster[i].nativeShadow < shadowCount;
					const float shadowRadius = admitted ? frame->sources[i].light.radius * DX12Native::StaticShadowReach(frame->rtShadowsOverdrive) : 0.0f;
					const float radius = std::max(frame->raster[i].radius, shadowRadius * 1.00001f);
					observed.push_back({ { p.x, p.y, p.z }, radius });
				}
				const auto& residency = observation->residency;
				const auto old = previous ? previous->clusterMembership : nullptr;
				const bool sameScene = old && previous->rtShadowsOverdrive == frame->rtShadowsOverdrive &&
				                       old->scope == frame->scope &&
				                       old->sceneIdentity == frame->sceneIdentity;
				const bool samePartition = sameScene && residency && old->preparedCount == frame->preparedCount;
				if (!observed.empty() && samePartition && EnvelopesCover(old->envelopes, observed)) {
					frame->clusterMembership = old;
				} else if (!observed.empty() && residency) {
					auto membership = std::make_shared<ClusterMembership>();
					membership->preparedCount = frame->preparedCount;
					membership->scope = frame->scope;
					membership->sceneIdentity = frame->sceneIdentity;
					const auto retained = samePartition ?
					                          std::span<const Sphere>(old->envelopes) :
					                          std::span<const Sphere>{};
					if (UpdateEnvelopes(observed, retained, membership->envelopes))
						frame->clusterMembership = std::move(membership);
				}
			}
			if (frame->overflowCount && (!previous || !previous->overflowCount))
				logger::warn("[NativeLLF] Fixed DX11 light ABI capacity exceeded: {} emitters could not be published", frame->overflowCount);
			const auto count = uint32_t(frame->raster.size());
			frame->dirtyBegin = 0;
			frame->dirtyEnd = count;
			if (previous) {
				frame->previousRasterRevision = previous->rasterRevision;
				const auto dirty = DeliveryPolicy::Compare<ClusteredLighting::NativeLightData>(previous->raster, frame->raster,
					[](const auto& left, const auto& right) { return std::memcmp(&left, &right, sizeof(left)) == 0; });
				frame->dirtyBegin = dirty.first;
				frame->dirtyEnd = dirty.last;
				if (dirty.identical)
					frame->rasterRevision = previous->rasterRevision;
			}
			if (!frame->rasterRevision)
				frame->rasterRevision = rasterSerial.fetch_add(1, std::memory_order_relaxed) + 1;
			if (Canceled()) {
				Cancel();
				return;
			}
			TracyPlot("NativeLLF.inputLights", int64_t(frame->inputCount));
			TracyPlot("NativeLLF.publishedLights", int64_t(frame->sources.size()));
			TracyPlot("DX12.Workload.EligibleLights", int64_t(frame->adaptiveEligible));
			TracyPlot("DX12.Workload.ExcludedLights", int64_t(frame->adaptiveExcluded));
			TracyPlot("NativeLLF.authoredShadow", int64_t(frame->authoredShadowCount));
			TracyPlot("NativeLLF.inheritedShadow", int64_t(frame->inheritedShadowCount));
			TracyPlot("NativeLLF.countPromotedShadow", int64_t(frame->promotedShadowCount));
			TracyPlot("NativeLLF.shadowEligible", int64_t(frame->shadowLights.size()));
			TracyPlot("NativeLLF.overflow", int64_t(frame->overflowCount));
			owner->lastFrame = frame->frame;
			owner->previous = frame;
			owner->scheduler->RecordPublication(Lane::Grouping);
			owner->Complete(std::move(frame));
		}
	};

	void Producer::AsyncState::TrySchedule()
	{
		std::scoped_lock lock(mutex);
		if (scheduled || !pending || closing.load(std::memory_order_acquire))
			return;
		scheduled = true;
		bool accepted = false;
		try {
			accepted = scheduler->TrySubmit(DX12::TaskLane::LightCollection, [self = shared_from_this()] {
				std::shared_ptr<Observation> input;
				{
					std::scoped_lock guard(self->mutex);
					input = std::exchange(self->pending, nullptr);
				}
				if (!input || self->closing.load(std::memory_order_acquire) || globals::game::quitGame) {
					self->Complete(nullptr);
					return;
				}
				try {
					auto job = std::make_shared<Work>(self, std::move(input));
					if (job->Canceled())
						job->Cancel();
					else
						job->Begin();
				} catch (...) {
					self->Complete(nullptr);
					logger::warn("[NativeLLF] Native inventory collection failed");
				}
			});
		} catch (...) {}
		if (!accepted)
			scheduled = false;
	}

	void Producer::AsyncState::Complete(std::shared_ptr<Frame> result)
	{
		{
			std::scoped_lock lock(mutex);
			if (result && !closing.load(std::memory_order_acquire)) {
				ready.store(std::move(result), std::memory_order_release);
				scheduler->RecordPublication(DX12::TaskLane::LightCollection);
			}
			scheduled = false;
		}
		TrySchedule();
	}

	void Producer::InvalidateInventory()
	{
		if (const auto old = async.exchange(nullptr, std::memory_order_acq_rel))
			old->Close();
		selected.reset();
		selectedFrame = observedFrame = UINT32_MAX;
		observedGrid.reset();
		previousObservation.reset();
		preparedCandidates.clear();
		preparedHandles.clear();
	}

	void Producer::Reset()
	{
		InvalidateInventory();
		{
			std::scoped_lock lock(particleBatchMutex);
			particleInput.ClearEmitters();
		}
		placedIntensity.Clear();
		std::scoped_lock lock(metadataMutex);
		metadata.clear();
		metadataFrame = 0;
	}

	json InventoryStatus(const Frame& inventory)
	{
		return { { "frame", inventory.frame }, { "input", inventory.inputCount },
			{ "prepared", inventory.preparedCount }, { "unified", inventory.unifiedCount },
			{ "excluded", inventory.excludedCount }, { "adaptiveStage", inventory.workloadStage },
			{ "adaptiveEligible", inventory.adaptiveEligible }, { "adaptiveExcluded", inventory.adaptiveExcluded },
			{ "adaptiveAdmitted", inventory.sources.size() }, { "groupingPublications", inventory.groupingPublications },
			{ "revision", inventory.revision }, { "rasterRevision", inventory.rasterRevision },
			{ "reusedInputs", inventory.reusedInputs }, { "changedInputs", inventory.changedInputs } };
	}

	std::shared_ptr<const Frame> Producer::GetLatest() const
	{
		const auto state = async.load(std::memory_order_acquire);
		if (!state || state->closing.load(std::memory_order_acquire))
			return {};
		const auto result = state->ready.load(std::memory_order_acquire);
		return result && result->settingsRevision == inputSettingsRevision.load(std::memory_order_acquire) ? result : nullptr;
	}

	std::shared_ptr<const Frame> Producer::Get(uint32_t frame) const
	{
		return selectedFrame == frame ? selected : nullptr;
	}

	std::shared_ptr<const Frame> Producer::AcquireFrame(uint32_t frame, bool pinMissing)
	{
		if (selectedFrame == frame)
			return selected;
		selectedFrame = pinMissing ? frame : UINT32_MAX;
		selected.reset();
		if (frame == UINT32_MAX || !globals::features::dx12Control.IsActive() ||
			globals::features::dx12Resources().IsLoading() || !globals::state || globals::state->isMapMenuOpen)
			return {};
		const auto candidate = GetLatest();
		const auto location = Util::GetPlayerSpatialLocation();
		const auto* node = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr;
		const auto& scene = globals::features::dx12NativeScene();
		if (candidate && location && candidate->scope == SceneScope(*location) &&
			candidate->sceneIdentity == reinterpret_cast<uintptr_t>(node) &&
			candidate->settings == scene.NativeLLFSpatialSettings()) {
			selectedFrame = frame;
			selected = candidate;
		}
		return selected;
	}

	void Producer::ObserveFrame(uint32_t frame)
	{
		if (observedFrame == frame)
			return;
		const auto scheduler = DX12::GetTaskScheduler();
		const auto node = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr;
		const auto location = Util::GetPlayerSpatialLocation();
		const auto* cell = location ? location->cell : nullptr;
		if (!scheduler || !node || !cell || frame == UINT32_MAX || globals::features::dx12Resources().IsLoading() ||
			!globals::state || globals::state->isMapMenuOpen || (cell->IsExteriorCell() && !location->worldspace)) {
			DX12::WorkloadBudget().PauseTiming();
			InvalidateInventory();
			return;
		}
		DX12::WorkloadBudget().ObserveFrame(frame, Util::GetQpcTicks(), Util::GetQpcFrequency());
		[[maybe_unused]] const auto workload = DX12::WorkloadBudget().Snapshot();
		TracyPlot("DX12.Workload.PreFGFPS", workload.fps);
		TracyPlot("DX12.Workload.Stage", int64_t(workload.stage));
		TracyPlot("DX12.Workload.RequestedStage", int64_t(workload.requestedStage));
		TracyPlot("DX12.Workload.AppliedPressure", workload.appliedPressure);
		TracyPlot("DX12.Workload.FastFrameMs", workload.fastMs);
		TracyPlot("DX12.Workload.SlowFrameMs", workload.slowMs);
		auto grid = globals::features::dx12Resources().GetGrid();
		const uint32_t scope = SceneScope(*location);
		if (grid && grid->requested.front().scope != scope)
			grid.reset();
		auto state = async.load(std::memory_order_acquire);
		if (!state || state->scope != scope || state->sceneIdentity != reinterpret_cast<uintptr_t>(node)) {
			InvalidateInventory();
			try {
				state = std::make_shared<AsyncState>(scheduler, scope, reinterpret_cast<uintptr_t>(node));
			} catch (...) {
				logger::warn("[NativeLLF] Unable to allocate native inventory state");
				return;
			}
			async.store(state, std::memory_order_release);
		}
		observedFrame = frame;
		try {
			auto input = Observe(*node, frame, scope, grid);
			{
				std::scoped_lock lock(state->mutex);
				if (state->closing.load(std::memory_order_acquire))
					return;
				if (state->pending)
					scheduler->RecordCancellation(DX12::TaskLane::LightCollection);
				state->pending = std::move(input);
			}
			state->TrySchedule();
		} catch (...) {
			logger::warn("[NativeLLF] Engine observation failed");
		}
	}

	struct Producer::LiveCollection
	{
		Observation* input;
		const Observation* previous;
		const Frame* visual;
		uint32_t frame;
		bool reuseOwner, reuse, compatibleVisual, interior, cellHasRooms;
		std::unordered_set<uint64_t>& seen;
		std::unordered_set<uint32_t>& livePlaced;
		uint32_t &skippedLights, &ownerReads, &ownerReuses;
	};

	struct Producer::PreparedCollection
	{
		Observation* input;
		const Observation* previous;
		const Frame* visual;
		uint32_t frame;
		bool reuse, compatibleVisual;
		const std::unordered_set<uint32_t>& livePlaced;
		std::unordered_map<uint32_t, AuthoredLight>& observedForms;
		uint32_t &preparedLookups, &preparedHandleHits;
	};

	std::shared_ptr<Producer::Observation> Producer::BeginObservation(RE::ShadowSceneNode& node, uint32_t frame,
		uint32_t scope, const std::shared_ptr<const DX12::Grid>& grid)
	{
		{
			std::scoped_lock lock(metadataMutex);
			++metadataFrame;
			if (metadataFrame % Policy::kMetadataRetentionFrames == 0)
				std::erase_if(metadata, [&](const auto& entry) { return Policy::Expired(metadataFrame, entry.second.lastSeen); });
		}
		placedIntensity.Refresh();
		auto input = std::make_shared<Observation>();
		input->frame = frame;
		input->scope = scope;
		input->residency = grid;
		input->sceneIdentity = reinterpret_cast<uintptr_t>(&node);
		const auto& scene = globals::features::dx12NativeScene();
		input->settingsRevision = inputSettingsRevision.load(std::memory_order_acquire);
		input->settings = scene.NativeLLFSpatialSettings();
		input->interval = scene.NativeLLFObservationInterval();
		TracyPlot("DX12.Workload.LightObservationInterval", int64_t(input->interval));
		input->perLightVisibility = scene.UsesPerLightVisibility();
		input->rtShadowsOverdrive = input->perLightVisibility && scene.RTShadowsOverdrive();
		input->tracedVisibility = globals::features::dx12Control.ReplacesShadowMaps();
		if (const auto& direct = globals::features::dx12Control.GetIlluminationSettings().direct; input->tracedVisibility && direct.glowLamps) {
			input->glowing = scene.GlowingLamps();
			input->glowStrength = direct.glowStrength;
		}
		if (const auto* player = globals::game::player) {
			const auto position = player->GetPosition();
			if (std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z))
				input->playerPosition = position;
		}
		input->particleDetection = particleInput.DetectionEnabled();
		const int eyeCount = static_cast<int>(Util::EyeCount());
		for (int i = 0; i < eyeCount; ++i) {
			const auto eye = globals::game::frameBufferCached.GetCameraPosAdjust(i);
			input->eyes[i] = { eye.x, eye.y, eye.z };
		}
		return input;
	}

	bool Producer::RefreshPreparedCandidates(const std::shared_ptr<const DX12::Grid>& grid)
	{
		const bool changedTiles = !observedGrid || !grid || observedGrid->resident != grid->resident ||
		                          observedGrid->predictiveResident != grid->predictiveResident;
		if (changedTiles) {
			preparedCandidates = grid ? DX12Resources::CollectPreparedLights(*grid) : std::vector<DX12::PreparedLight>{};
			std::unordered_set<uint32_t> resident;
			resident.reserve(preparedCandidates.size());
			for (const auto& light : preparedCandidates)
				if (light.referenceID)
					resident.insert(light.referenceID);
			std::erase_if(preparedHandles, [&](const auto& entry) { return !resident.contains(entry.first); });
			observedGrid = grid;
		}
		return changedTiles;
	}

	void Producer::CollectLiveLight(const LiveCollection& context, RE::BSLight* source)
	{
		auto* input = context.input;
		const Observation* previous = context.previous;
		const Frame* visual = context.visual;
		const uint32_t frame = context.frame;
		const bool reuseOwner = context.reuseOwner;
		const bool reuse = context.reuse;
		const bool compatibleVisual = context.compatibleVisual;
		const bool interior = context.interior;
		auto& seen = context.seen;
		auto& livePlaced = context.livePlaced;
		auto& skippedLights = context.skippedLights;
		auto& ownerReads = context.ownerReads;
		auto& ownerReuses = context.ownerReuses;
		if (!source || !source->pointLight || !source->light)
			return;
		auto* ni = source->light.get();
		const auto identity = uint64_t(reinterpret_cast<uintptr_t>(ni));
		if (!seen.insert(identity).second)
			return;
		Observation::Live observed;
		observed.identity = identity;
		observed.sourceIdentity = reinterpret_cast<uintptr_t>(source);
		observed.lastUpdate = observed.lastOwnerUpdate = frame;
		observed.parentIdentity = reinterpret_cast<uintptr_t>(ni->parent);
		const auto& p = ni->world.translate;
		observed.hidden = ni->GetFlags().any(RE::NiAVObject::Flag::kHidden) ||
		                  !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z);
		bool reusedOwner = false;
		if (!observed.hidden) {
			const auto& raw = ni->GetLightRuntimeData();
			observed.rawValues = { raw.radius.x, raw.fade, raw.diffuse.red, raw.diffuse.green, raw.diffuse.blue };
			if (reuseOwner && !input->equipped.Contains(identity)) {
				const auto it = previous->liveIndices.find(identity);
				if (it != previous->liveIndices.end()) {
					const auto& cached = previous->live[it->second];
					const auto& player = *input->playerPosition;
					const bool samePosition = cached.position.x == p.x && cached.position.y == p.y && cached.position.z == p.z;
					const auto* parent = ni->parent;
					const bool sameAnchor = cached.flickers && parent && cached.rest.x == parent->world.translate.x &&
					                        cached.rest.y == parent->world.translate.y && cached.rest.z == parent->world.translate.z;
					const bool sameOwner = !cached.hidden && !cached.carried && cached.placedID && observed.parentIdentity &&
					                       cached.parentIdentity == observed.parentIdentity && cached.sourceIdentity == observed.sourceIdentity &&
					                       (samePosition || sameAnchor) && !cached.input.value.lightFlags.any(F::InverseSquare) &&
					                       !(PointLightFlags::GetRuntimeLightFlags(ni) & PointLightFlags::ToMask(F::InverseSquare));
					if (sameOwner && std::isfinite(raw.radius.x) && raw.radius.x >= 0) {
						bool excluded = false;
						if (compatibleVisual) {
							const auto old = visual->gameplay->sourceIndices.find(identity);
							const auto current = visual->sourceIndices.find(identity);
							excluded = old != visual->gameplay->sourceIndices.end() && old->second < visual->gameplay->slots.size() &&
							           current != visual->sourceIndices.end() && current->second == UINT32_MAX;
						}
						const auto distance = DX12::LightInfluenceDistance(double(p.x) - player.x, double(p.y) - player.y,
							double(p.z) - player.z, std::max(double(raw.radius.x), double(cached.input.value.radius)));
						if (!DX12::TaskScheduler::AdmitEngineWork(DX12::EngineWork::LiveLight, identity, frame,
								cached.lastOwnerUpdate, distance, excluded)) {
							++ownerReuses;
							const bool same = reuse && samePosition && !source->portalStrict && source->portalGraph &&
							                  !cached.input.value.lightFlags.any(F::Spot, F::PortalStrict) && cached.rawValues == observed.rawValues &&
							                  cached.input.value.lightFlags.any(F::NoWater) == !source->affectWater;
							if (same) {
								if (!preparedCandidates.empty())
									livePlaced.insert(cached.placedID);
								input->live.push_back(cached);
								++skippedLights;
								return;
							}
							observed.ownerID = cached.ownerID;
							observed.placedID = cached.placedID;
							observed.placedPosition = cached.placedPosition;
							observed.carried = cached.carried;
							observed.authored = cached.authored;
							observed.lastOwnerUpdate = cached.lastOwnerUpdate;
							reusedOwner = true;
						}
					}
				}
			}
		}
		const RE::TESObjectLIGH* authoredBase = nullptr;
		if (input->equipped.Contains(identity)) {
			observed.carried = true;
			observed.ownerID = globals::game::player->GetFormID();
		} else if (!reusedOwner) {
			ReadOwner(ni, observed.ownerID, observed.placedID, authoredBase, &observed.carried, &observed.placedPosition);
			++ownerReads;
		}
		if (observed.placedID && !preparedCandidates.empty())
			livePlaced.insert(observed.placedID);
		if (!observed.hidden) {
			if (!reusedOwner)
				observed.authored = FindMetadata(ni, authoredBase);
			const auto& authored = observed.authored;
			observed.input = ObserveLight(source, ni, authored);
			auto& value = observed.input.value;
			Feature::ApplyPointLightColorOverrides(value.color);
			observed.input.lodDimmer = LitLodDimmer(source, input->tracedVisibility);
			const bool authoredStrict = authored && authored->portalStrict;
			const bool strict = authoredStrict || source->portalStrict || !source->portalGraph;
			if (strict) {
				for (const auto& room : source->rooms)
					if (room)
						observed.rooms.push_back(static_cast<RE::NiNode*>(room));
				for (const auto& portal : source->portals)
					if (portal && portal->portalSharedNode)
						observed.rooms.push_back(static_cast<RE::NiNode*>(portal->portalSharedNode.get()));
				for (const auto& shared : source->portalSharedNodes)
					if (shared)
						observed.rooms.push_back(static_cast<RE::NiNode*>(shared));
			}
			value.lightFlags.set(!observed.rooms.empty(), F::PortalStrict);
			observed.hidden = Policy::AwaitingRoom(context.cellHasRooms, observed.carried, authoredStrict, source->portalStrict, !observed.rooms.empty());
			ClusteredLighting::NativeLightData scale{};
			placedIntensity.Apply(scale, placedSettings, source, ni, strict, interior);
			observed.input.placedScale = scale.fade;
			observed.position = float3{ p.x, p.y, p.z };
			observed.rest = observed.position;
			observed.flickers = !observed.carried && authored && authored->flickers;
			if (observed.flickers && ni->parent) {
				const auto& parent = ni->parent->world;
				const auto& rest = parent.translate;
				const auto offset = p - rest;
				if (ShadowCasterManager::WithinFlickerReach(offset.x, offset.y, offset.z, authored->movementAmplitude * parent.scale))
					observed.rest = float3{ rest.x, rest.y, rest.z };
			}
		}
		input->live.push_back(std::move(observed));
	}

	void Producer::CollectPreparedLights(const PreparedCollection& context)
	{
		auto* input = context.input;
		const Observation* previous = context.previous;
		const Frame* visual = context.visual;
		const uint32_t frame = context.frame;
		const bool reuse = context.reuse;
		const bool compatibleVisual = context.compatibleVisual;
		const auto& livePlaced = context.livePlaced;
		auto& observedForms = context.observedForms;
		auto& preparedLookups = context.preparedLookups;
		auto& preparedHandleHits = context.preparedHandleHits;
		for (const auto& value : preparedCandidates) {
			Observation::Prepared entry;
			entry.value = value;
			entry.lastUpdate = frame;
			if (value.referenceID && !livePlaced.contains(value.referenceID)) {
				const size_t ordinal = input->prepared.size();
				if (reuse && ordinal < previous->prepared.size()) {
					const auto& cached = previous->prepared[ordinal];
					const auto& player = *input->playerPosition;
					const auto& position = cached.value.position;
					const auto distance = DX12::LightInfluenceDistance(double(position.x) - player.x,
						double(position.y) - player.y, double(position.z) - player.z, value.radius);
					const bool excluded = compatibleVisual && visual->adaptiveExcludedPrepared.contains(value.referenceID);
					if (cached.value.referenceID == value.referenceID && cached.resolved && cached.enabled && !cached.authored.inverseSquare &&
						!DX12::TaskScheduler::AdmitEngineWork(DX12::EngineWork::PreparedLight, value.referenceID, frame,
							cached.lastUpdate, distance, excluded)) {
						input->prepared.push_back(cached);
						continue;
					}
				}
				RE::NiPointer<RE::TESObjectREFR> retained;
				if (const auto found = preparedHandles.find(value.referenceID); found != preparedHandles.end()) {
					retained = found->second.get();
					if (!retained || retained->GetFormID() != value.referenceID) {
						retained.reset();
						preparedHandles.erase(found);
					} else
						++preparedHandleHits;
				}
				auto* ref = retained.get();
				if (!ref) {
					ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(value.referenceID);
					++preparedLookups;
					if (ref && !ref->IsDeleted()) {
						const auto handle = ref->GetHandle();
						if (handle)
							preparedHandles.insert_or_assign(value.referenceID, handle);
					}
				}
				entry.resolved = ref != nullptr;
				if (ref && !ref->IsDisabled() && !ref->IsDeleted()) {
					auto* base = ref->GetObjectReference();
					if (const auto* form = base ? base->As<RE::TESObjectLIGH>() : nullptr) {
						const auto formID = form->GetFormID();
						if (const auto found = observedForms.find(formID); found != observedForms.end())
							entry.authored = found->second;
						else {
							entry.authored = ReadAuthored(*form);
							observedForms.emplace(formID, entry.authored);
						}
						entry.color = value.color;
						Feature::ApplyPointLightColorOverrides(entry.color);
						if (const auto position = PlacedPosition(*ref)) {
							entry.value.position = *position;
							const auto* cell = ref->GetParentCell();
							entry.enabled = Policy::PlacedLightShines(entry.authored.startsUnlit, cell && cell->IsAttached() && ref->Get3D());
						}
					}
				}
			}
			input->prepared.push_back(std::move(entry));
		}
	}

	std::shared_ptr<Producer::Observation> Producer::Observe(RE::ShadowSceneNode& node, uint32_t frame,
		uint32_t scope, const std::shared_ptr<const DX12::Grid>& grid)
	{
		ZoneScopedN("NativeLLF::EngineObservation");
		auto input = BeginObservation(node, frame, scope, grid);
		const bool changedTiles = RefreshPreparedCandidates(grid);
		input->preparedRevision = scope;
		const bool interior = Util::IsInterior();
		std::unordered_set<uint64_t> seen;
		std::unordered_set<uint32_t> livePlaced;
		const auto& runtimeData = node.GetRuntimeData();
		// An interior is without a graph only for the frames of a cell change.
		const bool cellHasRooms = interior && ShadowCasterManager::PortalGraphHasRooms(node).value_or(true);
		const size_t liveCapacity = size_t(runtimeData.activeShadowLights.size()) + runtimeData.activeLights.size();
		input->live.reserve(liveCapacity);
		const unsigned workloadStage = DX12::WorkloadBudget().Stage();
		input->workloadStage = workloadStage;
		input->workloadPressure = DX12::WorkloadBudget().AppliedPressure();
		input->engineEpoch = DX12::WorkloadBudget().ObservationEpoch();
		const auto previous = previousObservation;
		const auto visual = input->workloadPressure > 1.0 ? GetLatest() : nullptr;
		const bool compatibleVisual = visual && visual->scope == scope &&
		                              visual->sceneIdentity == input->sceneIdentity && visual->settingsRevision == input->settingsRevision && visual->gameplay;
		const bool reuseOwner = workloadStage && previous &&
		                        previous->scope == scope && previous->sceneIdentity == input->sceneIdentity &&
		                        previous->settingsRevision == input->settingsRevision && previous->settings == input->settings &&
		                        previous->engineEpoch == input->engineEpoch && previous->frame + 1u == frame && input->playerPosition.has_value();
		const bool reuse = reuseOwner && !changedTiles;
		if (workloadStage)
			input->liveIndices.reserve(liveCapacity);
		[[maybe_unused]] uint32_t skippedLights = 0, ownerReads = 0, ownerReuses = 0;
		seen.reserve(liveCapacity);
		if (!preparedCandidates.empty())
			livePlaced.reserve(liveCapacity);
		RE::NiPointer<RE::BSLight> firstPerson, thirdPerson;
#ifndef EXCLUSIVE_SKYRIM_VR
		const auto* camera = globals::game::playerCamera;
		if (!globals::game::isVR && globals::game::player && camera && camera->IsInFirstPerson()) {
			const auto& info = globals::game::player->GetInfoRuntimeData();
			firstPerson = info.firstPersonLight;
			thirdPerson = info.thirdPersonLight;
		}
#endif
		const auto* held = firstPerson ? firstPerson->light.get() : nullptr;
		input->equipped.first = reinterpret_cast<uintptr_t>(held);
		input->equipped.third = thirdPerson ? reinterpret_cast<uintptr_t>(thirdPerson->light.get()) : 0;
		const LiveCollection liveCollection{ input.get(), previous.get(), visual.get(), frame, reuseOwner, reuse, compatibleVisual,
			interior, cellHasRooms, seen, livePlaced, skippedLights, ownerReads, ownerReuses };
		for (const auto& light : runtimeData.activeShadowLights)
			CollectLiveLight(liveCollection, light.get());
		for (const auto& light : runtimeData.activeLights)
			CollectLiveLight(liveCollection, light.get());
		if (held && held->parent && !seen.contains(input->equipped.first)) {
			input->equipped.supplemental = true;
			CollectLiveLight(liveCollection, firstPerson.get());
		}
		input->prepared.reserve(preparedCandidates.size());
		std::unordered_map<uint32_t, AuthoredLight> observedForms;
		[[maybe_unused]] uint32_t preparedLookups = 0, preparedHandleHits = 0;
		const PreparedCollection preparedCollection{ input.get(), previous.get(), visual.get(), frame, reuse, compatibleVisual,
			livePlaced, observedForms, preparedLookups, preparedHandleHits };
		CollectPreparedLights(preparedCollection);
		if (skippedLights)
			DX12::WorkloadBudget().RecordSkippedLights(skippedLights);
		TracyPlot("DX12.Workload.SkippedLightUpdates", int64_t(skippedLights));
		TracyPlot("NativeLLF.liveOwnerObservations", int64_t(ownerReads));
		TracyPlot("NativeLLF.liveOwnerReuses", int64_t(ownerReuses));
		TracyPlot("NativeLLF.liveObservationRecords", int64_t(input->live.size()));
		TracyPlot("NativeLLF.preparedReferenceLookups", int64_t(preparedLookups));
		TracyPlot("NativeLLF.preparedReferenceHandleHits", int64_t(preparedHandleHits));
		TracyPlot("NativeLLF.preparedAuthoredForms", int64_t(observedForms.size()));
		{
			std::scoped_lock lock(particleBatchMutex);
			input->particles = particleInput.CaptureNative(input->eyes[0]);
		}
		std::ranges::sort(input->live, {}, &Observation::Live::identity);
		if (workloadStage) {
			input->liveIndices.clear();
			for (size_t i = 0; i < input->live.size(); ++i)
				input->liveIndices.emplace(input->live[i].identity, i);
		}
		previousObservation = workloadStage ? input : nullptr;
		return input;
	}

}
