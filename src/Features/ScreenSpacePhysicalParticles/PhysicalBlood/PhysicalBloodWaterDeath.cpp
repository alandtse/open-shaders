#include "PhysicalBlood.h"

#include "Globals.h"
#include "GpuPass.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>

namespace
{
	bool GetWaterDeathPosition(RE::Actor* a_actor, float2& a_position)
	{
		if (!a_actor || !a_actor->IsDead() || a_actor->IsMarkedForDeletion() ||
			!a_actor->Is3DLoaded() || a_actor->IsDisabled() || !a_actor->IsInWater())
			return false;
		const auto* root = a_actor->Get3D();
		if (!root || !std::isfinite(root->worldBound.center.x) ||
			!std::isfinite(root->worldBound.center.y) || !std::isfinite(a_actor->GetWaterHeight()))
			return false;
		a_position = float2{ root->worldBound.center.x, root->worldBound.center.y };
		return true;
	}
}

class PhysicalBlood::WaterDeathObserver final : public RE::BSTEventSink<RE::TESDeathEvent>
{
public:
	RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* a_event,
		RE::BSTEventSource<RE::TESDeathEvent>*) override
	{
		auto& feature = globals::features::physicalBlood;
		const auto epoch = feature.waterDeathEpoch.load(std::memory_order_acquire);
		if (!a_event || !a_event->dead || !a_event->actorDying ||
			!feature.IsEnabled() ||
			!feature.hookWaterDeathEnabled.load(std::memory_order_acquire))
			return RE::BSEventNotifyControl::kContinue;
		auto* actor = a_event->actorDying->As<RE::Actor>();
		if (!actor || !TargetBleeds(actor))
			return RE::BSEventNotifyControl::kContinue;
		const WaterDeathRequest request{ actor->GetHandle().native_handle(), epoch };
		if (request.actor) {
			for (auto& slot : feature.pendingWaterDeaths) {
				WaterDeathRequest empty{};
				if (slot.compare_exchange_strong(empty, request, std::memory_order_release,
						std::memory_order_relaxed))
					break;
			}
		}
		return RE::BSEventNotifyControl::kContinue;
	}
};

void PhysicalBlood::InstallWaterDeathObserver()
{
	static WaterDeathObserver observer;
	if (auto* events = RE::ScriptEventSourceHolder::GetSingleton())
		events->AddEventSink<RE::TESDeathEvent>(&observer);
}

void PhysicalBlood::ResetWaterDeaths()
{
	waterDeathEpoch.fetch_add(1U, std::memory_order_acq_rel);
	for (auto& request : pendingWaterDeaths)
		request.store({}, std::memory_order_release);
	recentDeaths = {};
	waterDeathTime = 0.0;
	nextWaterDeathPoll = 0.0;
}

void PhysicalBlood::UpdateWaterDeaths(float a_deltaTime)
{
	hookWaterDeathEnabled.store(settings.waterDeathEnabled, std::memory_order_release);
	if (!settings.waterDeathEnabled) {
		if (waterDeathEnabledLastFrame)
			ResetWaterDeaths();
		waterDeathEnabledLastFrame = false;
		return;
	}
	waterDeathEnabledLastFrame = true;
	if (!std::isfinite(a_deltaTime) || a_deltaTime <= 0.0F)
		return;
	waterDeathTime += a_deltaTime;

	const auto epoch = waterDeathEpoch.load(std::memory_order_acquire);
	for (auto& slot : pendingWaterDeaths) {
		if (!slot.load(std::memory_order_acquire).actor)
			continue;
		const auto request = slot.exchange({}, std::memory_order_acq_rel);
		if (!request.actor || request.epoch != epoch ||
			std::ranges::any_of(recentDeaths, [&](const auto& entry) {
				return entry.actor.native_handle() == request.actor;
			}))
			continue;
		RE::NiPointer<RE::Actor> actor;
		if (!RE::LookupReferenceByHandle(request.actor, actor) || !actor)
			continue;
		auto& entry = *std::ranges::min_element(recentDeaths, {}, &RecentDeath::expiresAt);
		entry = { actor->GetHandle(), waterDeathTime + settings.waterDeathDuration, waterDeathTime, 0.0F };
	}
	if (waterDeathTime < nextWaterDeathPoll)
		return;
	nextWaterDeathPoll = waterDeathTime + 0.1;

	bool addedMass = false;
	for (auto& entry : recentDeaths) {
		if (!entry.actor)
			continue;
		const auto actor = entry.actor.get();
		if (!actor || actor->IsMarkedForDeletion() || !actor->IsDead()) {
			entry = {};
			continue;
		}
		const float seconds = static_cast<float>(std::clamp(
			std::min(waterDeathTime, entry.expiresAt) - entry.sampledAt, 0.0, 0.25));
		entry.sampledAt = waterDeathTime;
		float2 position;
		if (GetWaterDeathPosition(actor.get(), position)) {
			const float mass = seconds * settings.waterDeathRate * settings.opacity;
			// 100.0F cap matches PhysicalBloodWaterDeathCS.hlsl to prevent uint fixed-point overflow.
			entry.pendingMass = std::min(entry.pendingMass + mass, 100.0F);
			addedMass |= mass > 0.0F;
		} else {
			entry.pendingMass = 0.0F;
		}
		if (waterDeathTime >= entry.expiresAt && entry.pendingMass == 0.0F)
			entry = {};
	}
	if (addedMass)
		waterActivityEpoch.fetch_add(1U, std::memory_order_release);
}

void PhysicalBlood::PaintWaterDeaths()
{
	if (!waterDeathPaintCS || !waterDeathPaintCB || !waterMixedSourceUAV ||
		!waterCoherentSourceUAV || !waterActivityUAV || globals::game::ui->GameIsPaused())
		return;
	WaterDeathPaintCB data{};
	data.center = waterFieldCenter;
	data.impactSizeMultiplier = settings.waterImpactSizeMultiplier;
	data.impactStrength = settings.waterImpactStrength;
	for (auto& entry : recentDeaths) {
		if (entry.pendingMass <= 0.0F)
			continue;
		float2 position;
		const auto actor = entry.actor.get();
		if (GetWaterDeathPosition(actor.get(), position)) {
			data.paints[data.count++] = float4{
				position.x, position.y, settings.waterDeathSpread, entry.pendingMass
			};
		} else {
			entry.pendingMass = 0.0F;
		}
		if (waterDeathTime >= entry.expiresAt && entry.pendingMass == 0.0F)
			entry = {};
	}
	if (!data.count)
		return;

	waterDeathPaintCB->Update(data);
	auto* context = globals::d3d::context;
	ID3D11Buffer* cb = waterDeathPaintCB->CB();
	ID3D11UnorderedAccessView* outputs[]{
		waterMixedSourceUAV.get(), waterActivityUAV.get(), nullptr, nullptr, waterCoherentSourceUAV.get(), waterTileUAV[currentWaterDensity].get()
	};
	context->CSSetConstantBuffers(7, 1, &cb);
	context->CSSetUnorderedAccessViews(0, 6, outputs, nullptr);
	context->CSSetShader(waterDeathPaintCS.get(), nullptr, 0);
	{
		CS_GPU_PASS("PhysicalBlood::WaterDeathPaint");
		context->Dispatch(1, 1, 1);
	}
	ID3D11UnorderedAccessView* clear[6]{};
	context->CSSetUnorderedAccessViews(0, 6, clear, nullptr);
	for (auto& entry : recentDeaths) {
		entry.pendingMass = 0.0F;
		if (waterDeathTime >= entry.expiresAt)
			entry = {};
	}
}

void PhysicalBlood::DumpCoatingDiagnostics(const std::filesystem::path& directory)
{
	if (waterDensityTexture[currentWaterDensity]) {
		Util::SaveTextureToFile(globals::d3d::device, globals::d3d::context,
			directory / "water-density.dds", waterDensityTexture[currentWaterDensity].get());
		Util::SaveTextureToFile(globals::d3d::device, globals::d3d::context,
			directory / "water-source.dds", waterMixedSourceTexture.get());
		logger::info("[Physical Blood] Water dump center=({}, {}) extent={}", waterFieldCenter.x, waterFieldCenter.y, kWaterFieldExtent);
	}
}

ScreenSpacePhysicalParticles::CoatingChannelState PhysicalBlood::CoatingState() const noexcept
{
	return { .enabled = IsEnabled(), .lifetime = settings.actorCoatingLifetime, .pigment = bloodDiffuseSRV.get() };
}

bool PhysicalBlood::BindCoatingWashWater(float4& mapping)
{
	mapping = float4{};
	if (!IsEnabled() || !waterMixedSourceUAV || !waterActivityUAV || !waterTileUAV[currentWaterDensity])
		return false;
	mapping = float4{ waterFieldCenter.x, waterFieldCenter.y, kWaterFieldExtent, 1 };
	ID3D11UnorderedAccessView* outputs[]{ waterMixedSourceUAV.get(), waterActivityUAV.get(), waterTileUAV[currentWaterDensity].get() };
	globals::d3d::context->CSSetUnorderedAccessViews(3, 3, outputs, nullptr);
	coatingWashBound = true;
	return true;
}
