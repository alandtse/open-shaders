#include "NativeLLF.h"

#include "CSEditor/EditorWindow.h"
#include "Features/LightLimitFix/Common.h"
#include "Features/LightLimitFix/RadiusMath.h"
#include "Features/LightLimitFix/ShadowCasterManager.h"
#include "Globals.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "Utils/Game.h"
#include "Utils/PointLightFlags.h"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace NativeLLF
{
	namespace
	{
		using F = PointLightFlags::Flags;
		using Policy::AuthoredLight;

		AuthoredLight ReadAuthored(const RE::TESObjectLIGH& light)
		{
			return Policy::MakeAuthoredLight(light.formID,
				light.data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kInverseSquare)),
				light.data.flags.any(RE::TES_LIGHT_FLAGS::kSpotlight, RE::TES_LIGHT_FLAGS::kSpotShadow),
				light.data.fallofExponent, light.data.fov,
				light.data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kLinear)),
				light.data.flags.any(RE::TES_LIGHT_FLAGS::kSpotShadow, RE::TES_LIGHT_FLAGS::kHemiShadow, RE::TES_LIGHT_FLAGS::kOmniShadow));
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

		bool Valid(const LightLimitFix::LightData& value)
		{
			return !value.lightFlags.any(F::Disabled) && std::isfinite(value.radius) && value.radius > 1e-4f &&
				std::isfinite(value.fade) && value.fade > 0.0f &&
				std::isfinite(value.color.x) && std::isfinite(value.color.y) && std::isfinite(value.color.z) &&
				(value.color.x + value.color.y + value.color.z) * value.fade > 1e-4f;
		}
	}

	Producer& Get()
	{
		static Producer producer;
		return producer;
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

	LightLimitFix::LightData Producer::BuildLight(RE::BSLight* source, RE::NiLight* light)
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
			if (authored->inverseSquare) snapshot.flags.set(F::InverseSquare);
			if (authored->linear) snapshot.flags.set(F::Linear);
			if (authored->spot) snapshot.flags.set(F::Spot);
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
		LightLimitFix::LightData result{};
		result.lightFlags = snapshot.flags;
		result.lightFlags.reset(F::Shadow);
		result.color = { snapshot.diffuse.red, snapshot.diffuse.green, snapshot.diffuse.blue };
		result.radius = snapshot.radius;
		result.fade = snapshot.fade;
		const bool inverse = result.lightFlags.any(F::InverseSquare);
		if ((inverse && editor.disableInvSqLights) || (!inverse && editor.disableRegularLights))
			result.lightFlags.set(F::Disabled);
		if (inverse) {
			result.fade *= 4.0f;
			result.radius = ISLMath::CalculateRadius(result.fade, authored ? authored->castsShadow : ShadowCasterManager::IsShadowLightType(source),
				snapshot.cutoffOverride, snapshot.size);
			result.fadeZone = 1.0f / std::min(result.radius, ISLMath::FadeZoneBase);
			result.sizeBias = ISLMath::ScaledUnitsSq * snapshot.size * snapshot.size * 0.5f;
		}
		result.invRadius = result.radius > 0 ? 1.0f / result.radius : 0.0f;
		PointLightFlags::SetPointLightTypeFlags(result.lightFlags, source);
		return result;
	}

	std::shared_ptr<const Frame> Producer::Get(uint32_t frame) const
	{
		auto result = publication.load(std::memory_order_acquire);
		return result && result->frame == frame ? result : nullptr;
	}

	void Producer::Reset()
	{
		publication.store(nullptr, std::memory_order_release);
		std::scoped_lock lock(metadataMutex);
		metadata.clear();
		metadataFrame = 0;
	}

	std::shared_ptr<const Frame> Producer::Collect(LightLimitFix& transport, RE::ShadowSceneNode& node, uint32_t frame, uint32_t capacity)
	{
		if (auto existing = Get(frame))
			return existing;
		{
			std::scoped_lock lock(metadataMutex);
			++metadataFrame;
			if (metadataFrame % Policy::kMetadataRetentionFrames == 0)
				std::erase_if(metadata, [&](const auto& entry) { return Policy::Expired(metadataFrame, entry.second.lastSeen); });
		}
		auto next = std::make_shared<Frame>();
		next->frame = frame;
		if (const auto* cell = Util::GetPlayerCell()) next->cell = cell->GetFormID();
		next->raster.reserve(capacity);
		next->sources.reserve(capacity);
		transport.roomNodes.clear();
		std::unordered_set<const RE::NiLight*> seen;
		std::unordered_set<uint32_t> livePlaced;
		const auto append = [&](const LightLimitFix::LightData& raster, Source source) {
			if (next->raster.size() >= capacity || !Valid(raster))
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
			uint32_t owner = 0, placed = 0;
			ReadOwner(ni, owner, placed);
			if (placed) livePlaced.insert(placed);
			if (ni->GetFlags().any(RE::NiAVObject::Flag::kHidden) ||
				ShadowCasterManager::IsSuppressed(reinterpret_cast<uintptr_t>(source)))
				return;
			auto* shadow = skyrim_cast<RE::BSShadowLight*>(source);
			const auto authored = FindMetadata(ni);
			const bool authoredShadow = authored ? authored->castsShadow : shadow != nullptr;
			const int32_t slot = shadow ? ShadowCasterManager::GetShadowSlot(shadow) : -1;
			const bool slotValid = slot >= 0 && static_cast<uint32_t>(slot) < ShadowCasterManager::GetInstalledSlotCount();
			const bool strict = source->portalStrict || !source->portalGraph;
			auto raster = transport.BuildNativeLightData(source, strict, authoredShadow, slotValid ? uint32_t(slot) : 0u, slotValid);
			const auto& p = ni->world.translate;
			if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
				return;
			Source record{};
			record.authoredShadow = authoredShadow;
			record.light.referenceID = placed ? placed : owner;
			record.light.runtimeIdentity = reinterpret_cast<uintptr_t>(ni);
			record.light.position = { p.x, p.y, p.z };
			record.light.color = raster.color;
			record.light.fade = raster.fade;
			record.light.radius = raster.radius;
			record.light.emitterRadius = std::sqrt(std::max(raster.sizeBias, 0.0f));
			record.light.flags = raster.lightFlags.underlying();
			record.spot = raster.lightFlags.any(F::Spot);
			if (record.spot && shadow) {
				std::array<float, 16> inverse{};
				record.projectionValid = ShadowCasterManager::GetLightProjection(shadow, record.worldToSpot.data(), inverse.data()) &&
					std::ranges::all_of(record.worldToSpot, [](float x) { return std::isfinite(x); });
			}
			append(raster, std::move(record));
		};
		const auto& scene = node.GetRuntimeData();
		for (const auto& light : scene.activeShadowLights) collect(light.get());
		for (const auto& light : scene.activeLights) collect(light.get());
		// A prepared emitter must never duplicate a live or disabled placed source.
		for (const auto& prepared : globals::features::dx12Resources.GetPreparedLights()) {
			if (next->raster.size() >= capacity || !prepared.referenceID || livePlaced.contains(prepared.referenceID))
				continue;
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(prepared.referenceID);
			auto* base = ref ? ref->GetObjectReference() : nullptr;
			const auto* form = base ? base->As<RE::TESObjectLIGH>() : nullptr;
			if (!form)
				continue;
			const auto authored = ReadAuthored(*form);
			// A prepared spotlight without a live projection is not a point-light substitute.
			if (authored.spot)
				continue;
			LightLimitFix::LightData raster{};
			raster.color = prepared.color;
			Feature::ApplyPointLightColorOverrides(raster.color);
			raster.fade = prepared.fade;
			raster.radius = prepared.radius;
			raster.lightFlags.set(F::OmniDirectional);
			if (authored.linear) raster.lightFlags.set(F::Linear);
			if (authored.inverseSquare) {
				raster.lightFlags.set(F::InverseSquare);
				raster.fade *= 4.0f;
				raster.radius = ISLMath::CalculateRadius(raster.fade, authored.castsShadow, authored.cutoff, authored.size);
				raster.fadeZone = 1.0f / std::min(raster.radius, ISLMath::FadeZoneBase);
				raster.sizeBias = ISLMath::ScaledUnitsSq * authored.size * authored.size * 0.5f;
			}
			raster.invRadius = raster.radius > 0 ? 1.0f / raster.radius : 0.0f;
			transport.SetLightPosition(raster, { prepared.position.x, prepared.position.y, prepared.position.z });
			Source record{};
			record.authoredShadow = authored.castsShadow;
			record.light = prepared;
			record.light.color = raster.color;
			record.light.fade = raster.fade;
			record.light.radius = raster.radius;
			record.light.emitterRadius = std::sqrt(std::max(raster.sizeBias, 0.0f));
			record.light.flags = raster.lightFlags.underlying();
			append(raster, std::move(record));
			livePlaced.insert(prepared.referenceID);
		}
		// Existing particle recognition is a shared engine input, not a second scene walk.
		eastl::vector<LightLimitFix::LightData> particles;
		transport.ProcessQueuedParticleLights(particles);
		for (const auto& particle : particles) {
			if (next->raster.size() >= capacity)
				break;
			Source record{};
			const auto& p = particle.positionWS[0].data;
			const auto& eye = transport.eyePositionCached[0];
			record.light.position = { p.x + eye.x, p.y + eye.y, p.z + eye.z };
			record.light.color = particle.color;
			record.light.fade = particle.fade;
			record.light.radius = particle.radius;
			record.light.flags = particle.lightFlags.underlying();
			const auto previous = next->raster.size();
			append(particle, std::move(record));
			if (next->raster.size() != previous) ++next->particleCount;
		}
		publication.store(next, std::memory_order_release);
		return next;
	}
}
