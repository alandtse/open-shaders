#include "NativeLLF.h"

#include "CSEditor/EditorWindow.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Features/LightLimitFix/Common.h"
#include "Features/LightLimitFix/RadiusMath.h"
#include "Features/LightLimitFix/ShadowCasterMath.h"
#include "Globals.h"
#include "RE/B/BSShadowLight.h"
#include "RE/N/NiPointLight.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "ShaderCache.h"
#include "Features/DX12/DX12TaskScheduler.h"
#include "Utils/Game.h"
#include "Utils/PointLightFlags.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstring>
#include <numeric>
#include <tuple>
#include <unordered_set>

namespace NativeLLF
{
	namespace
	{
		using F = PointLightFlags::Flags;
		using Policy::AuthoredLight;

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
			result.movementAmplitude = light.data.flickerMovementAmplitude;
			return result;
		}

		void ReadOwner(const RE::NiLight* light, uint32_t& owner, uint32_t& placed) noexcept
		{
			__try {
				if (auto* ref = Util::FindSceneOwner(light)) {
					owner = ref->GetFormID();
					auto* base = ref->GetObjectReference();
					if (base && base->As<RE::TESObjectLIGH>())
						placed = owner;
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

		float4 EmitterCone(const RE::NiAVObject& emitter, float fov)
		{
			// Skyrim's local forward is +Y. Particle systems lack authored light cones.
			const auto& r = emitter.world.rotate.entry;
			const float tangent = std::tan(fov * std::numbers::pi_v<float> / 360.0f);
			return MakeCone({ r[0][1], r[1][1], r[2][1] }, 1.0f / (tangent * tangent));
		}

		float4 LiveSpotCone(RE::BSLight* source, RE::NiLight* light, const std::optional<AuthoredLight>& authored)
		{
			if (auto* spot = skyrim_cast<RE::BSShadowLight*>(source); spot && spot->GetIsFrustumLight()) {
				std::array<float, 16> projection{}, inverse{};
				if (Util::GetEngineLightProjection(spot, projection.data(), inverse.data()) &&
					std::ranges::all_of(projection, [](float x) { return std::isfinite(x); })) {
					// Engine matrices multiply a row-vector: the W column gives the forward axis.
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
			}
			// An engine frustum without a populated shadow descriptor is still a spotlight.
			return EmitterCone(*light, authored && authored->spot ? authored->coneFov : 90.0f);
		}

		void SetLightPosition(const Frame& frame, ClusteredLighting::LightData& light, const RE::NiPoint3& position)
		{
			for (size_t eye = 0; eye < frame.eyePositions.size(); ++eye) {
				const auto relative = position - frame.eyePositions[eye];
				light.positionWS[eye].data = { relative.x, relative.y, relative.z };
			}
		}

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

		float EvaluateEmitterLuminance(const Source& source, const ClusteredLighting::LightData& data,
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

		bool Valid(const ClusteredLighting::LightData& value)
		{
			return !value.lightFlags.any(F::Disabled) && std::isfinite(value.radius) && value.radius > 1e-4f &&
			       std::isfinite(value.fade) && value.fade > 0.0f &&
			       std::isfinite(value.color.x) && std::isfinite(value.color.y) && std::isfinite(value.color.z) &&
			       (value.color.x + value.color.y + value.color.z) * value.fade > 1e-4f;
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
	}

	void Producer::AdvanceParticleInput()
	{
		particleInput.AdvanceFrame();
	}

	void Producer::ObserveLightCreation(RE::NiLight* light, const RE::TESObjectLIGH& authored)
	{
		if (!light)
			return;
		try {
			std::scoped_lock lock(metadataMutex);
			if (metadata.size() < Policy::kMetadataCapacityMultiplier * DX12::kMaxPreparedLights || metadata.contains(light))
				metadata.insert_or_assign(light, MetadataEntry{ RE::NiPointer<RE::NiLight>(light), ReadAuthored(authored), metadataFrame });
		} catch (const std::exception& e) {
			logger::warn("[NativeLLF] Authored light observation failed: {}", e.what());
		}
	}

	std::optional<AuthoredLight> Producer::FindMetadata(RE::NiLight* light)
	{
		{
			std::scoped_lock lock(metadataMutex);
			if (auto it = metadata.find(light); it != metadata.end()) {
				it->second.lastSeen = metadataFrame;
				return it->second.authored;
			}
		}
		const auto formID = PointLightFlags::GetRuntimeLightFormID(light);
		const auto* form = formID ? RE::TESForm::LookupByID<RE::TESObjectLIGH>(formID) : nullptr;
		uint32_t owner = 0, placed = 0;
		if (!form) {
			ReadOwner(light, owner, placed);
			auto* ref = placed ? RE::TESForm::LookupByID<RE::TESObjectREFR>(placed) : nullptr;
			auto* base = ref ? ref->GetObjectReference() : nullptr;
			form = base ? base->As<RE::TESObjectLIGH>() : nullptr;
		}
		if (!form)
			return std::nullopt;
		ObserveLightCreation(light, *form);
		return ReadAuthored(*form);
	}

	ClusteredLighting::LightData Producer::BuildLight(RE::BSLight* source, RE::NiLight* light)
	{
		const auto& raw = light->GetLightRuntimeData();
		const auto authored = FindMetadata(light);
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
		// Shared creation metadata also carries placement-specific overrides for attached lights.
		if (PointLightFlags::GetRuntimeLightFlags(light) & PointLightFlags::ToMask(F::Initialised)) {
			const auto* ext = LLFCommon::RuntimeLightDataExt::Get(light);
			snapshot.flags = ext->flags;
			snapshot.size = ext->size;
			snapshot.cutoffOverride = ext->cutoffOverride;
			snapshot.lighFormId = ext->lighFormId;
		}
		const auto& editor = EditorWindow::GetSingleton()->lightEditor;
		editor.ApplyOverrides(light, &snapshot);
		ClusteredLighting::LightData result{};
		result.lightFlags = snapshot.flags;
		result.lightFlags.reset(F::Shadow);
		result.color = { snapshot.diffuse.red, snapshot.diffuse.green, snapshot.diffuse.blue };
		result.radius = snapshot.radius;
		result.fade = snapshot.fade;
		auto* shadowLight = skyrim_cast<RE::BSShadowLight*>(source);
		const bool inverse = result.lightFlags.any(F::InverseSquare);
		if ((inverse && editor.disableInvSqLights) || (!inverse && editor.disableRegularLights))
			result.lightFlags.set(F::Disabled);
		if (inverse) {
			result.fade *= 4.0f;
			result.radius = ISLMath::CalculateRadius(result.fade, authored ? authored->castsShadow : shadowLight != nullptr,
				snapshot.cutoffOverride, snapshot.size);
			result.fadeZone = 1.0f / std::min(result.radius, ISLMath::FadeZoneBase);
			result.sizeBias = ISLMath::ScaledUnitsSq * snapshot.size * snapshot.size * 0.5f;
		}
		result.invRadius = result.radius > 0 ? 1.0f / result.radius : 0.0f;
		// Engine frustum classification and authored spotlight metadata take
		// precedence over stale extension flags (including OmniDirectional).
		const bool directional = (shadowLight && shadowLight->GetIsFrustumLight()) ||
		                         (authored && authored->spot) || result.lightFlags.any(F::Spot);
		if (directional) {
			result.lightFlags.set(F::Spot);
			result.lightFlags.reset(F::OmniDirectional);
			result.nativeSpot = LiveSpotCone(source, light, authored);
		} else {
			result.lightFlags.reset(F::Spot);
			PointLightFlags::SetPointLightTypeFlags(result.lightFlags, source);
		}
		return result;
	}

	ClusteredLighting::LightData Producer::BuildGeometryLight(RE::BSLight* source, RE::NiLight* light, bool inWorld, bool interior)
	{
		auto value = BuildLight(source, light);
		value.fade *= source->lodDimmer;
		const bool strict = source->portalStrict || !source->portalGraph;
		placedIntensity.Refresh();
		placedIntensity.Apply(value, placedSettings, source, light, strict, interior);
		if (inWorld)
			Feature::ApplyPointLightColorOverrides(value.color);
		return value;
	}

	void Producer::ApplyParticleType(ClusteredLighting::LightData& value, const RE::NiAVObject& emitter)
	{
		const uint32_t mode = globals::features::dx12NativeScene.ParticleLightMode();
		if (!mode)
			return;
		value.lightFlags.reset(F::Spot);
		value.lightFlags.set(F::OmniDirectional);
		value.nativeSpot = {};
		if (mode == 2u) {
			value.nativeSpot = EmitterCone(emitter, 90.0f);
			if (value.nativeSpot.w > 0.0f) {
				value.lightFlags.reset(F::OmniDirectional);
				value.lightFlags.set(F::Spot);
			}
		}
	}

	std::shared_ptr<const Frame> Producer::Get(uint32_t frame) const
	{
		auto result = publication.load(std::memory_order_acquire);
		return result && result->frame == frame ? result : nullptr;
	}

	std::optional<float> Producer::GetPointLuminance(const RE::NiLight* light, const RE::NiLight* reference, const RE::NiPoint3& target) const
	{
		if (light == reference)
			return 0.0f;
		const auto frame = GetLatest();
		if (!frame)
			return std::nullopt;

		const auto identity = reinterpret_cast<uintptr_t>(light);
		const auto entry = frame->sourceIndices.find(identity);
		if (entry == frame->sourceIndices.end())
			return std::nullopt;
		const uint32_t index = entry->second;
		if (index >= frame->sources.size())
			return 0.0f;

		const auto& source = frame->sources[index];
		const auto& emitter = source.light;
		const auto referenceEntry = frame->sourceIndices.find(reinterpret_cast<uintptr_t>(reference));
		if (emitter.runtimeIdentity != identity ||
			(referenceEntry != frame->sourceIndices.end() && referenceEntry->second == index))
			return 0.0f;

		return EvaluateEmitterLuminance(source, frame->raster[index], target, false);
	}

	void Producer::AddSupplementalLuminance(const RE::ShadowSceneNode* node, const RE::NiLight* reference,
		const RE::NiPoint3& target, int& hits, float& luminance) const
	{
		const auto frame = GetLatest();
		if (!frame || frame->sceneIdentity != reinterpret_cast<uintptr_t>(node))
			return;

		const auto referenceEntry = frame->sourceIndices.find(reinterpret_cast<uintptr_t>(reference));
		for (uint32_t index = 0; index < frame->sources.size(); ++index) {
			const auto& source = frame->sources[index];
			const auto& data = frame->raster[index];
			const bool particle = data.lightFlags.any(F::Particle);
			if (source.light.runtimeIdentity ||
				!(particle ? frame->particleDetectionEnabled : source.prepared) ||
				(referenceEntry != frame->sourceIndices.end() && referenceEntry->second == index))
				continue;

			const float contribution = EvaluateEmitterLuminance(source, data, target, particle);
			if (contribution > 0.0f) {
				luminance += contribution;
				++hits;
			}
		}
	}

	struct Producer::GroupingWork
	{
		std::atomic<std::shared_ptr<const SpatialPolicy::Publication>> ready;
		std::atomic<bool> busy{ false };
		std::atomic<bool> closing{ false };
		bool failureLogged = false;
	};

	void Producer::UpdateGrouping(SpatialPolicy::Signature signature, uint32_t interval)
	{
		if (!spatial || !SpatialPolicy::CanReuseGrouping(spatial->signature, signature, interval)) {
			const auto ready = groupingWorker ? groupingWorker->ready.load(std::memory_order_acquire) : nullptr;
			if (ready && SpatialPolicy::SameSignature(ready->signature, signature)) {
				spatial = ready;
				++backgroundGroupingPublications;
			} else {
				auto computed = std::make_shared<SpatialPolicy::Publication>();
				computed->signature = std::move(signature);
				SpatialPolicy::BuildGrouping(*computed);
				spatial = std::move(computed);
			}
			++groupingPublications;
			return;
		}

		if (!DX12Native::NativeLightObservationDue(signature.frame + 1u, spatial->signature.frame, interval) ||
			SpatialPolicy::SameSignature(spatial->signature, signature))
			return;

		const auto scheduler = DX12::GetTaskScheduler();
		if (!scheduler)
			return;
		if (!groupingWorker)
			groupingWorker = std::make_shared<GroupingWork>();
		auto worker = groupingWorker;
		if (worker->busy.exchange(true, std::memory_order_acq_rel))
			return;

		bool accepted = false;
		try {
			accepted = scheduler->TrySubmit(DX12::TaskLane::Grouping, [worker, scheduler, signature = std::move(signature)]() mutable {
				const SKSE::stl::scope_exit completedTask([&]() noexcept { worker->busy.store(false, std::memory_order_release); });
				if (worker->closing.load(std::memory_order_acquire) || globals::game::quitGame) {
					scheduler->RecordCancellation(DX12::TaskLane::Grouping);
					return;
				}
				try {
					auto candidate = std::make_shared<SpatialPolicy::Publication>();
					candidate->signature = std::move(signature);
					SpatialPolicy::BuildGrouping(*candidate);
					if (!worker->closing.load(std::memory_order_acquire)) {
						worker->ready.store(std::move(candidate), std::memory_order_release);
						scheduler->RecordPublication(DX12::TaskLane::Grouping);
					} else {
						scheduler->RecordCancellation(DX12::TaskLane::Grouping);
					}
					worker->failureLogged = false;
				} catch (...) {
					if (!worker->failureLogged)
						logger::warn("[NativeLLF] Background light grouping failed");
					worker->failureLogged = true;
				}
			});
		} catch (...) {}
		if (!accepted)
			worker->busy.store(false, std::memory_order_release);
	}

	void Producer::Reset()
	{
		publication.store(nullptr, std::memory_order_release);
		particleInput.ClearEmitters();
		placedIntensity.Clear();
		spatial.reset();
		if (groupingWorker)
			groupingWorker->closing.store(true, std::memory_order_release);
		groupingWorker.reset();
		stationaryGroups.clear();
		groupingPublications = 0;
		backgroundGroupingPublications = 0;
		std::scoped_lock lock(metadataMutex);
		metadata.clear();
		metadataFrame = 0;
	}

	void Producer::Consolidate(Frame& frame, uint32_t capacity)
	{
		auto& scene = globals::features::dx12NativeScene;
		const auto settings = scene.NativeLLFSpatialSettings();
		const auto interval = scene.NativeLLFObservationInterval();
		if (spatial && spatial->signature.settings != settings)
			stationaryGroups.clear();
		frame.inputCount = uint32_t(frame.sources.size());
		std::vector<size_t> representative(frame.sources.size());
		std::iota(representative.begin(), representative.end(), size_t{ 0 });
		std::vector<uint64_t> originalIdentities;
		originalIdentities.reserve(frame.sources.size());
		std::vector<size_t> prepared, runtime;
		for (size_t i = 0; i < frame.sources.size(); ++i) {
			auto& source = frame.sources[i];
			source.light.nativeShadowEligible = !source.spot || source.projectionValid;
			originalIdentities.push_back(source.light.runtimeIdentity);
			(source.prepared ? prepared : runtime).push_back(i);
		}

		// NativeLLF owns both consumer inventories. Grouping must be valid on
		// the frame it is used; an async miss must not publish ungrouped lights.
		if ((settings.unify || settings.exclude) && !runtime.empty()) {
			SpatialPolicy::Signature signature;
			signature.scope = frame.cell;
			if (const auto grid = globals::features::dx12Resources.GetGrid()) {
				signature.scope = grid->requested.front().scope;
				signature.revision = grid->geometryRevision;
			}
			signature.frame = frame.frame;
			signature.settings = settings;
			const auto fill = [&](auto& target, const auto& indices) {
				target.reserve(indices.size());
				for (size_t i : indices) {
					const auto& source = frame.sources[i];
					const auto& light = source.light;
					const auto& p = source.flickers || source.prepared ? source.restPosition : light.position;
					target.push_back({ { p.x, p.y, p.z }, light.referenceID,
						light.runtimeIdentity, source.spot });
				}
			};
			const auto order = [&](size_t i) {
				const auto& light = frame.sources[i].light;
				// A live identifiable emitter is the stable representative of a
				// mixed runtime group, rather than a transient particle sample.
				return std::tuple{ light.runtimeIdentity == 0, light.referenceID, light.runtimeIdentity };
			};
			std::stable_sort(prepared.begin(), prepared.end(), [&](size_t a, size_t b) { return order(a) < order(b); });
			std::stable_sort(runtime.begin(), runtime.end(), [&](size_t a, size_t b) { return order(a) < order(b); });
			fill(signature.prepared, prepared);
			fill(signature.runtime, runtime);
			UpdateGrouping(std::move(signature), interval);

			const auto merge = [&](size_t anchor, const std::vector<size_t>& members, bool moveOrigin) {
				auto& source = frame.sources[anchor];
				auto& light = source.light;
				auto& raster = frame.raster[anchor];
				const bool additive = moveOrigin || settings.additive;
				double red = 0, green = 0, blue = 0, x = 0, y = 0, z = 0, weightSum = 0;
				bool stationary = source.flickers;
				bool allStrict = raster.lightFlags.any(F::PortalStrict);
				std::array<uint32_t, 4> rooms{};
				uint64_t membership = 0;
				uint64_t runtimeGroupKey = 0;
				const auto add = [&](size_t index) {
					const auto& member = frame.sources[index];
					const auto& value = member.light;
					const auto& data = frame.raster[index];
					const double r = std::max(0.0f, value.color.x) * value.fade;
					const double g = std::max(0.0f, value.color.y) * value.fade;
					const double b = std::max(0.0f, value.color.z) * value.fade;
					const double weight = .2126 * r + .7152 * g + .0722 * b;
					const auto& position = member.flickers || member.prepared ? member.restPosition : value.position;
					red += r;
					green += g;
					blue += b;
					weightSum += weight;
					x += weight * position.x;
					y += weight * position.y;
					z += weight * position.z;
					stationary |= member.flickers;
					const uint64_t id = value.runtimeIdentity ? value.runtimeIdentity : uint64_t(value.referenceID);
					// Anonymous particle samples can fluctuate in count without a
					// different physical flickering emitter joining the group.
					if (id)
						membership ^= id + 0x9e3779b97f4a7c15ull + (membership << 6) + (membership >> 2);
					if (value.runtimeIdentity && (!runtimeGroupKey || value.runtimeIdentity < runtimeGroupKey))
						runtimeGroupKey = value.runtimeIdentity;
					if (moveOrigin) {
						light.nativeShadowEligible |= value.nativeShadowEligible;
						allStrict &= data.lightFlags.any(F::PortalStrict);
						std::array<uint32_t, 4> memberRooms{};
						static_assert(sizeof(memberRooms) == sizeof(data.roomFlags));
						std::memcpy(memberRooms.data(), &data.roomFlags, sizeof(data.roomFlags));
						for (size_t i = 0; i < rooms.size(); ++i) rooms[i] |= memberRooms[i];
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
				// Prepared non-additive absorbs its neighbors without inheriting
				// their emission, attenuation, room mask or shadow properties.
				if (additive) {
					const auto toFloat = [](double value) { return float(std::min(value, double(std::numeric_limits<float>::max()))); };
					light.color = { toFloat(red), toFloat(green), toFloat(blue) };
					light.fade = 1.0f;
					if (moveOrigin && weightSum > 0)
						light.position = { float(x / weightSum), float(y / weightSum), float(z / weightSum) };
				}
				if (!moveOrigin)
					light.position = source.restPosition;

				// A flickering cluster is a stationary emitter for its stable
				// membership, including radiance and radius, not just its origin.
				const uint64_t key = source.prepared && light.referenceID ?
				                         (1ull << 63) | light.referenceID :
				                         runtimeGroupKey;
				if (stationary && key) {
					auto& frozen = stationaryGroups[key];
					if (frozen.cell == frame.cell && frozen.frame + 1u == frame.frame && frozen.members == membership) {
						light.position = frozen.value.position;
						light.color = frozen.value.color;
						light.fade = frozen.value.fade;
						light.radius = frozen.value.radius;
						light.emitterRadius = frozen.value.emitterRadius;
					}
					frozen = { frame.cell, frame.frame, membership, light };
				}
				raster.color = light.color;
				raster.fade = light.fade;
				raster.radius = light.radius;
				raster.invRadius = 1.0f / light.radius;
				if (raster.lightFlags.any(F::InverseSquare))
					raster.fadeZone = 1.0f / std::min(light.radius, ISLMath::FadeZoneBase);
				// Prepared emitters remain authoritative even in additive mode:
				// absorbed lights contribute emission, not a new portal footprint.
				// A runtime group combines the known rooms; Force Portal Strict
				// keeps that footprint even when an anonymous particle has no room.
				if (moveOrigin) {
					const bool hasRooms = std::ranges::any_of(rooms, [](uint32_t word) { return word != 0; });
					if (allStrict || (scene.ForcePortalStrict() && hasRooms)) {
						raster.lightFlags.set(F::PortalStrict);
						std::memcpy(&raster.roomFlags, rooms.data(), sizeof(raster.roomFlags));
					} else {
						raster.lightFlags.reset(F::PortalStrict);
						raster.roomFlags = uint32_t(0);
					}
				}
				light.flags = raster.lightFlags.underlying();
				SetLightPosition(frame, raster, { light.position.x, light.position.y, light.position.z });
			};
			const auto& grouping = spatial->grouping;
			for (size_t i = 0; i < grouping.preparedRuntime.size(); ++i) {
				const auto& members = grouping.preparedRuntime[i];
				frame.excludedCount += uint32_t(members.size());
				merge(prepared[i], members, false);
			}
			for (const auto& members : grouping.runtimeGroups) {
				if (members.empty())
					continue;
				frame.unifiedCount += uint32_t(members.size() - 1);
				merge(runtime[members.front()], members, true);
			}
		} else {
			spatial.reset();
		}
		std::erase_if(stationaryGroups, [&](const auto& entry) { return entry.second.cell != frame.cell || entry.second.frame != frame.frame; });

		// Build both outputs from the same representative order, with prepared
		// anchors first. Original live identities survive merging as slot aliases.
		std::vector<Source> sources;
		std::vector<ClusteredLighting::LightData> raster;
		sources.reserve(frame.sources.size());
		raster.reserve(frame.raster.size());
		std::vector<uint32_t> outputIndex(frame.sources.size(), UINT32_MAX);
		frame.particleCount = 0;
		const auto append = [&](const auto& indices) {
			for (size_t i : indices) {
				if (representative[i] != i)
					continue;
				if (sources.size() >= capacity)
					break;
				outputIndex[i] = uint32_t(sources.size());
				if (frame.raster[i].lightFlags.any(F::Particle))
					++frame.particleCount;
				sources.push_back(std::move(frame.sources[i]));
				raster.push_back(frame.raster[i]);
			}
		};
		append(prepared);
		frame.preparedCount = uint32_t(sources.size());
		append(runtime);
		for (size_t i = 0; i < representative.size(); ++i)
			if (originalIdentities[i] && representative[i] != SIZE_MAX)
				frame.sourceIndices.insert_or_assign(originalIdentities[i], outputIndex[representative[i]]);
		frame.sources = std::move(sources);
		frame.raster = std::move(raster);
		frame.groupingPublications = groupingPublications;
		frame.backgroundGroupingPublications = backgroundGroupingPublications;
	}

	ClusteredLighting::LightData Producer::BuildSceneLight(Frame& frame, RE::BSLight* source, bool portalStrict)
	{
		auto* ni = source->light.get();
		auto light = BuildLight(source, ni);
		Feature::ApplyPointLightColorOverrides(light.color);
		light.fade *= source->lodDimmer;
		if (portalStrict) {
			const auto addRoom = [&](RE::NiNode* node) {
				if (!node)
					return;
				auto it = frame.roomIndices.find(node);
				if (it == frame.roomIndices.end()) {
					if (frame.roomIndices.size() >= sizeof(light.roomFlags) * CHAR_BIT)
						return;
					const auto index = static_cast<uint8_t>(frame.roomIndices.size());
					frame.roomIndices.insert_or_assign(node, index);
					light.roomFlags.SetBit(index, 1);
				} else {
					light.roomFlags.SetBit(it->second, 1);
				}
			};
			for (const auto& room : source->rooms)
				if (room)
					addRoom(static_cast<RE::NiNode*>(room));
			for (const auto& portal : source->portals)
				if (portal && portal->portalSharedNode)
					addRoom(static_cast<RE::NiNode*>(portal->portalSharedNode.get()));
			light.lightFlags.set(F::PortalStrict);
		}
		placedIntensity.Apply(light, placedSettings, source, ni, portalStrict, Util::IsInterior());
		SetLightPosition(frame, light, ni->world.translate);
		return light;
	}

	std::shared_ptr<const Frame> Producer::CaptureFrame(uint32_t frame)
	{
		const auto node = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr;
		if (!node || frame == UINT32_MAX) {
			Reset();
			return {};
		}
		if (auto existing = Get(frame))
			return existing;

		placedIntensity.Refresh();
		return Collect(*node, frame, ClusteredLighting::kMaxLights);
	}

	std::shared_ptr<const Frame> Producer::Collect(RE::ShadowSceneNode& node, uint32_t frame, uint32_t capacity)
	{
		{
			std::scoped_lock lock(metadataMutex);
			++metadataFrame;
			if (metadataFrame % Policy::kMetadataRetentionFrames == 0)
				std::erase_if(metadata, [&](const auto& entry) { return Policy::Expired(metadataFrame, entry.second.lastSeen); });
		}
		auto next = std::make_shared<Frame>();
		next->frame = frame;
		next->sceneIdentity = reinterpret_cast<uintptr_t>(&node);
		next->particleDetectionEnabled = particleInput.DetectionEnabled();
		if (const auto* cell = Util::GetPlayerCell())
			next->cell = cell->GetFormID();
		next->raster.reserve(capacity);
		next->sources.reserve(capacity);
		const int eyeCount = static_cast<int>(Util::EyeCount());
		for (int eyeIndex = 0; eyeIndex < eyeCount; ++eyeIndex) {
			const auto eye = globals::game::frameBufferCached.GetCameraPosAdjust(eyeIndex);
			next->eyePositions[eyeIndex] = { eye.x, eye.y, eye.z };
		}
		std::unordered_set<const RE::NiLight*> seen;
		std::unordered_set<uint32_t> livePlaced;
		const auto preparedLights = globals::features::dx12Resources.GetPreparedLights();
		std::unordered_map<uint32_t, const DX12::PreparedLight*> preparedByID;
		for (const auto& light : preparedLights)
			if (light.referenceID)
				preparedByID.try_emplace(light.referenceID, &light);
		const auto append = [&](const ClusteredLighting::LightData& raster, Source source) {
			if (!Valid(raster))
				return;
			next->raster.push_back(raster);
			next->sources.push_back(std::move(source));
		};
		const auto collect = [&](RE::BSLight* source) {
			if (!source || !source->pointLight || !source->light)
				return;
			auto* ni = source->light.get();
			if (!seen.insert(ni).second)
				return;
			next->sourceIndices.try_emplace(reinterpret_cast<uintptr_t>(ni), UINT32_MAX);
			uint32_t owner = 0, placed = 0;
			ReadOwner(ni, owner, placed);
			if (placed)
				livePlaced.insert(placed);
			if (ni->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return;
			const auto authored = FindMetadata(ni);
			const bool strict = source->portalStrict || !source->portalGraph ||
			                    (globals::features::dx12NativeScene.ForcePortalStrict() && Util::IsInterior());
			auto raster = BuildSceneLight(*next, source, strict);
			const auto& p = ni->world.translate;
			if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
				return;
			Source record{};
			record.prepared = placed && preparedByID.contains(placed);
			record.light.referenceID = placed ? placed : owner;
			record.light.runtimeIdentity = reinterpret_cast<uintptr_t>(ni);
			record.light.position = { p.x, p.y, p.z };
			record.restPosition = record.light.position;
			record.flickers = authored && authored->flickers;
			if (record.prepared) {
				record.restPosition = preparedByID.at(placed)->position;
			} else if (record.flickers && ni->parent) {
				const auto& local = ni->local.translate;
				if (ShadowCasterManager::WithinFlickerReach(local.x, local.y, local.z, authored->movementAmplitude)) {
					const auto& rest = ni->parent->world.translate;
					if (std::isfinite(rest.x) && std::isfinite(rest.y) && std::isfinite(rest.z))
						record.restPosition = { rest.x, rest.y, rest.z };
				}
			}
			record.light.color = raster.color;
			record.light.fade = raster.fade;
			record.light.radius = raster.radius;
			record.light.emitterRadius = std::sqrt(std::max(raster.sizeBias, 0.0f));
			record.light.flags = raster.lightFlags.underlying();
			record.light.nativeSpot = raster.nativeSpot;
			record.spot = raster.lightFlags.any(F::Spot);
			record.projectionValid = raster.nativeSpot.w > 0.0f;
			// Never publish a projectionless spotlight as an omnidirectional light.
			if (record.spot && !record.projectionValid)
				return;
			append(raster, std::move(record));
		};
		const auto& scene = node.GetRuntimeData();
		for (const auto& light : scene.activeShadowLights) collect(light.get());
		for (const auto& light : scene.activeLights) collect(light.get());
		// A placed reference may create several live emitters. Only one can
		// represent the prepared anchor; otherwise all attached emitters would
		// be protected from exclusion and runtime unification.
		std::unordered_map<uint32_t, size_t> liveAnchors;
		for (size_t i = 0; i < next->sources.size(); ++i) {
			auto& source = next->sources[i];
			if (!source.prepared)
				continue;
			const auto id = source.light.referenceID;
			const auto [it, inserted] = liveAnchors.try_emplace(id, i);
			if (inserted)
				continue;
			auto& old = next->sources[it->second];
			const auto& position = preparedByID.at(id)->position;
			using DX12Native::FullShadowDetail::DistanceSquared;
			const double distance = DistanceSquared(source.light.position, position);
			const double previous = DistanceSquared(old.light.position, position);
			if (distance < previous || (distance == previous && source.light.runtimeIdentity < old.light.runtimeIdentity)) {
				old.prepared = false;
				it->second = i;
			} else {
				source.prepared = false;
			}
		}
		// A prepared emitter must never duplicate a live or disabled placed source.
		for (const auto& prepared : preparedLights) {
			if (!prepared.referenceID || livePlaced.contains(prepared.referenceID))
				continue;
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(prepared.referenceID);
			if (!ref || ref->IsDisabled() || ref->IsDeleted())
				continue;
			auto* base = ref->GetObjectReference();
			const auto* form = base ? base->As<RE::TESObjectLIGH>() : nullptr;
			if (!form)
				continue;
			const auto authored = ReadAuthored(*form);
			// A prepared spotlight without a live projection is not a point-light substitute.
			if (authored.spot)
				continue;
			ClusteredLighting::LightData raster{};
			raster.color = prepared.color;
			Feature::ApplyPointLightColorOverrides(raster.color);
			raster.fade = prepared.fade;
			raster.radius = prepared.radius;
			raster.lightFlags.set(F::OmniDirectional);
			// Prepared-only emitters lack live room membership; do not attach an empty strict mask.
			if (authored.linear)
				raster.lightFlags.set(F::Linear);
			if (authored.inverseSquare) {
				raster.lightFlags.set(F::InverseSquare);
				raster.fade *= 4.0f;
				raster.radius = ISLMath::CalculateRadius(raster.fade, authored.castsShadow, authored.cutoff, authored.size);
				raster.fadeZone = 1.0f / std::min(raster.radius, ISLMath::FadeZoneBase);
				raster.sizeBias = ISLMath::ScaledUnitsSq * authored.size * authored.size * 0.5f;
			}
			raster.invRadius = raster.radius > 0 ? 1.0f / raster.radius : 0.0f;
			SetLightPosition(*next, raster, { prepared.position.x, prepared.position.y, prepared.position.z });
			Source record{};
			record.prepared = true;
			record.light = prepared;
			record.restPosition = prepared.position;
			record.flickers = authored.flickers;
			record.light.color = raster.color;
			record.light.fade = raster.fade;
			record.light.radius = raster.radius;
			record.light.emitterRadius = std::sqrt(std::max(raster.sizeBias, 0.0f));
			record.light.flags = raster.lightFlags.underlying();
			record.light.nativeSpot = raster.nativeSpot;
			append(raster, std::move(record));
			livePlaced.insert(prepared.referenceID);
		}
		// Existing particle recognition is a shared engine input, not a second scene walk.
		eastl::vector<ClusteredLighting::LightData> particles;
		particleInput.Collect(particles, next->eyePositions.data(), eyeCount,
			&Producer::ApplyParticleType, globals::features::dx12NativeScene.ParticleLightMode() == 2u);
		for (const auto& particle : particles) {
			Source record{};
			const auto& p = particle.positionWS[0].data;
			const auto& eye = next->eyePositions[0];
			record.light.position = { p.x + eye.x, p.y + eye.y, p.z + eye.z };
			record.restPosition = record.light.position;
			record.light.color = particle.color;
			record.light.fade = particle.fade;
			record.light.radius = particle.radius;
			record.light.flags = particle.lightFlags.underlying();
			record.light.nativeSpot = particle.nativeSpot;
			record.spot = particle.lightFlags.any(F::Spot);
			record.projectionValid = particle.nativeSpot.w > 0.0f;
			append(particle, std::move(record));
		}
		// Apply the consumer capacity only after consolidation. Prepared lights
		// are emitted first, so runtime collection cannot exhaust their slots.
		Consolidate(*next, capacity);
		publication.store(next, std::memory_order_release);
		return next;
	}
}
