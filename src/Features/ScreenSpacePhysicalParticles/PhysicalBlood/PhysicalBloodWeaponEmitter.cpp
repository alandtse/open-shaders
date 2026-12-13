#include "PhysicalBlood.h"

#include "Features/ScreenSpacePhysicalParticles/Collision/ActorCollisionProvider.h"
#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/MathUtils.h"
#include "Utils/PerfUtils.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace
{
	constexpr std::uint32_t kActivationSlotEmpty = 0;
	constexpr std::uint32_t kActivationSlotWriting = 1;
	constexpr std::uint32_t kActivationSlotReady = 2;
	constexpr float kMaximumEndpointStep = 512.0F;
}

void PhysicalBlood::SetupTrailResources()
{
	if (trailCurveBuffer)
		return;
	trailNewbornCB = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<TrailNewbornCB>(), "PhysicalBlood::TrailNewbornCB");
	trailCurveBuffer = std::make_unique<Buffer>(StructuredBufferDesc<TrailCurveGPU>(kTrailCurveCapacity, false, false), nullptr, "PhysicalBlood::TrailCurves");
	D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srv.Buffer.NumElements = static_cast<UINT>(kTrailCurveCapacity);
	trailCurveBuffer->CreateSRV(srv);
}

bool PhysicalBlood::ResolveBladeEndpoints(
	RE::Actor& a_actor, std::size_t a_handIndex, std::uint32_t a_weaponFormID,
	ActiveWeaponTrail& a_trail, ResolvedBlade& a_result) const
{
	if (!a_trail.source.nodeName.empty())
		return ScreenSpacePhysicalParticles::ResolveAttackTrail(a_actor, a_trail.source,
			settings.weaponTrailLength, a_trail, a_result);
	return ScreenSpacePhysicalParticles::ResolveWeaponBlade(a_actor, a_handIndex,
		a_weaponFormID, settings.weaponTrailLength, a_trail, a_result);
}

bool PhysicalBlood::QueueWeaponTrailActivation(
	RE::Actor& a_actor,
	std::uint32_t a_weaponFormID,
	std::size_t a_handIndex,
	const ScreenSpacePhysicalParticles::AttackTrailSource& a_source) noexcept
{
	return QueueWeaponTrailRequest(
		a_actor, a_weaponFormID, a_handIndex, true, a_source);
}

bool PhysicalBlood::QueueWeaponTrailRequest(
	RE::Actor& a_actor,
	std::uint32_t a_weaponFormID,
	std::size_t a_handIndex,
	bool a_activate,
	const ScreenSpacePhysicalParticles::AttackTrailSource& a_source) noexcept
{
	if (a_handIndex >= kTrailHandCount || (a_weaponFormID == 0 && a_source.nodeName.empty()))
		return false;
	const auto actor = a_actor.GetHandle();
	if (!actor)
		return false;
	const auto epoch = trailActivationEpoch.load(std::memory_order_acquire);
	const auto start = pendingTrailWriteCursor.fetch_add(
		1U, std::memory_order_relaxed);
	for (std::size_t offset = 0; offset < pendingTrailRequests.size(); ++offset) {
		auto& slot = pendingTrailRequests[(start + static_cast<std::uint32_t>(offset)) %
										  pendingTrailRequests.size()];
		auto expected = kActivationSlotEmpty;
		if (!slot.state.compare_exchange_strong(
				expected,
				kActivationSlotWriting,
				std::memory_order_acquire,
				std::memory_order_relaxed)) {
			continue;
		}
		slot.request = {
			actor,
			a_weaponFormID,
			epoch,
			static_cast<std::uint8_t>(a_handIndex),
			a_activate,
			a_source,
			Util::GetNowSecs()
		};
		slot.state.store(kActivationSlotReady, std::memory_order_release);
		return true;
	}
	if (a_activate)
		droppedTrailActivations.fetch_add(1U, std::memory_order_relaxed);
	return false;
}

void PhysicalBlood::ApplyWeaponTrailRequest(
	const PendingTrailRequest& a_request)
{
	if (!a_request.actor || a_request.handIndex >= kTrailHandCount)
		return;
	if (!a_request.source.nodeName.empty() && !a_request.source.precisionCapsule &&
		std::ranges::any_of(activeWeaponTrails, [&](const auto& trail) {
			return trail.actor == a_request.actor && trail.source.precisionCapsule &&
			       trail.emitting && trail.endTime > trailTime;
		}))
		return;
	if (a_request.source.precisionCapsule) {
		for (auto& trail : activeWeaponTrails) {
			if (trail.actor == a_request.actor && !trail.source.nodeName.empty() &&
				!trail.source.precisionCapsule)
				ReleaseWeaponTrail(trail);
		}
	}
	ActiveWeaponTrail* available{};
	for (auto& trail : activeWeaponTrails) {
		if (trail.actor == a_request.actor &&
			trail.source.nodeName == a_request.source.nodeName &&
			(!a_request.source.nodeName.empty() || trail.handIndex == a_request.handIndex)) {
			available = std::addressof(trail);
			break;
		}
		if (!available && !trail.actor) {
			available = std::addressof(trail);
		}
	}
	if (!available) {
		if (a_request.activate)
			droppedTrailActivations.fetch_add(1U, std::memory_order_relaxed);
		return;
	}
	if (available->actor && available->weaponFormID != a_request.weaponFormID)
		ReleaseWeaponTrail(*available);
	if (!available->actor) {
		available->actor = a_request.actor;
		available->weaponFormID = a_request.weaponFormID;
		available->handIndex = a_request.handIndex;
		available->source = a_request.source;
	}
	if (a_request.activate) {
		if (!a_request.source.nodeName.empty()) {
			if (available->source.localBase.GetSquaredDistance(a_request.source.localBase) > 0.01F ||
				available->source.localTip.GetSquaredDistance(a_request.source.localTip) > 0.01F) {
				available->history = {};
				available->pendingCurves.clear();
				available->pendingDuration = 0;
				available->emissionPhase = 0;
			}
			available->source = a_request.source;
		}
		const double wallSpan = trailSampleWallSeconds - trailPreviousWallSeconds;
		const double fraction = wallSpan > 0 ? std::clamp((a_request.timeSeconds - trailPreviousWallSeconds) / wallSpan, 0.0, 1.0) : 1.0;
		const double hit = trailTime - trailFrameDelta * (1 - fraction);
		if (!available->emitting)
			available->hitTime = hit;
		else
			available->hitTime = std::min(available->hitTime, hit);
		available->emitting = true;
		available->endTime = std::max(available->endTime, hit + std::max(settings.weaponTrailDuration, 0.01F));
	}
}

void PhysicalBlood::ReleaseWeaponTrail(ActiveWeaponTrail& trail) noexcept
{
	trail = {};
}

void PhysicalBlood::EmitTrailSegment(ActiveWeaponTrail& trail, std::size_t segment)
{
	using namespace ScreenSpacePhysicalParticles::Core;
	if (!trail.emitting || sharedOwnerFeature == kInvalidRoute || sharedTrailFlyingTemplate == kInvalidRoute)
		return;
	const auto& history = trail.history;
	const auto start = history.samples[segment].time, end = history.samples[segment + 1].time;
	const auto [u0, u1] = BloodTrail::Clip(start, end, trail.hitTime, trail.endTime);
	if (u1 <= u0)
		return;
	const float dt = static_cast<float>(end - start);
	const auto base = history.Segment(segment, false), tip = history.Segment(segment, true);
	TrailCurveGPU curve{};
	const auto pack = [](const auto& c) {
		return std::array<float4, 4>{ float4{ c.p0.x, c.p0.y, c.p0.z, 0 }, float4{ c.p1.x, c.p1.y, c.p1.z, 0 },
			float4{ c.m0.x, c.m0.y, c.m0.z, 0 }, float4{ c.m1.x, c.m1.y, c.m1.z, 0 } };
	};
	curve.base = pack(base);
	curve.tip = pack(tip);
	curve.timing = float4{ u0, u1, dt, 0 };
	float length = 0;
	auto previous = tip.Position(u0);
	for (unsigned i = 1; i <= 32; ++i) {
		const auto point = tip.Position(u0 + (u1 - u0) * i / 32.0F);
		length += point.GetDistance(previous);
		previous = point;
		curve.arc[i] = length;
	}
	if (!std::isfinite(length))
		return;
	trail.pendingCurves.emplace_back(curve, start);
	trail.pendingDuration += (u1 - u0) * dt;
	if (trail.pendingDuration >= .055F || trail.pendingCurves.size() == 8 || end >= trail.endTime)
		FlushTrailEmission(trail);
}

void PhysicalBlood::FlushTrailEmission(ActiveWeaponTrail& trail)
{
	using namespace ScreenSpacePhysicalParticles::Core;
	if (trail.pendingCurves.empty())
		return;
	float length = 0;
	for (const auto& [curve, time] : trail.pendingCurves)
		length += curve.arc[32];
	const float span = length * std::max(settings.weaponTrailDropletsPerUnit, 0.0F);
	const auto count = static_cast<std::uint32_t>(std::min(std::floor(trail.emissionPhase + span), static_cast<float>(ParticleRuntime::kMaximumCapacity)));
	const float phase = trail.emissionPhase;
	trail.emissionPhase = std::fmod(trail.emissionPhase + span, 1.0F);
	if (!count) {
		trail.pendingCurves.clear();
		trail.pendingDuration = 0;
		return;
	}
	const auto curves = static_cast<std::uint32_t>(trail.pendingCurves.size());
	if (trailCurveSerial > 0x3fffffffU - curves - 1)
		trailCurveSerial = 0;
	const auto serial = trailCurveSerial + 1;
	trailCurveSerial += curves;
	for (std::uint32_t i = 0; i < curves; ++i) {
		const auto slot = (serial + i) % kTrailCurveCapacity;
		trailCurves[slot] = trail.pendingCurves[i].first;
		trailCurves[slot].identity = { serial, curves, std::bit_cast<std::uint32_t>(length), 0 };
		trailCurveTimes[slot] = trail.pendingCurves[i].second;
	}
	auto request = BuildTrailBurst();
	const auto& origin = trail.pendingCurves.front().first.base[0];
	request.origin = float3{ origin.x, origin.y, origin.z };
	request.seed = NextRandom();
	request.count = count;
	request.particleTemplate = sharedTrailFlyingTemplate;
	request.ownerFeature = sharedOwnerFeature;
	request.priority = 100;
	request.payloadID = serial;
	request.emissionStartPhase = phase;
	request.emissionSpan = span;
	const bool queued = ParticleRuntime::GetSingleton().QueueBurst(request);
	if (queued) {
		++trailDiagnostics.queuedSegments;
		waterActivityEpoch.fetch_add(1U, std::memory_order_release);
	}
	trail.pendingCurves.clear();
	trail.pendingDuration = 0;
}

void PhysicalBlood::UpdateWeaponTrails(float delta)
{
	trailDiagnostics = {};
	trailPreviousWallSeconds = trailSampleWallSeconds;
	trailSampleWallSeconds = Util::GetNowSecs();
	trailFrameDelta = std::isfinite(delta) && delta > 0 ? delta : 0;
	if (!settings.weaponTrailsEnabled || settings.weaponTrailDropletsPerUnit <= 0 || settings.weaponTrailLength <= 0 || trailShaderCompileFailed) {
		if (weaponTrailsEnabledLastFrame)
			ResetWeaponTrails();
		weaponTrailsEnabledLastFrame = false;
		return;
	}
	weaponTrailsEnabledLastFrame = true;
	if (!trailFrameDelta)
		return;
	trailTime += delta;
	SetupTrailResources();
	const auto* camera = globals::game::playerCamera;
	const bool firstPerson = camera && camera->IsInFirstPerson();
	if (diagnosticTrail.exchange(false) && !firstPerson) {
		if (auto* player = globals::game::player; player && player->Is3DLoaded()) {
			ActiveWeaponTrail poseTest;
			ResolvedBlade blade{};
			const auto* equipped = player->GetEquippedObject(false);
			const bool resolved = equipped && ScreenSpacePhysicalParticles::ResolveWeaponBlade(*player, 0,
												  equipped->GetFormID(), settings.weaponTrailLength, poseTest, blade, true);
			const auto base = resolved ? blade.base - player->GetPosition() : RE::NiPoint3{};
			const auto tip = resolved ? blade.tip - player->GetPosition() : RE::NiPoint3{};
			logger::info("SSPP blade probe: firstPerson={} resolved={} player-relative base=({}, {}, {}) tip=({}, {}, {})",
				camera && camera->IsInFirstPerson(), resolved, base.x, base.y, base.z, tip.x, tip.y, tip.z);
			ActiveWeaponTrail test;
			test.emitting = true;
			test.hitTime = trailTime - .08;
			test.endTime = trailTime;
			const auto center = player->GetPosition() + RE::NiPoint3{ 0, 120, 90 };
			for (unsigned i = 0; i < 4; ++i) {
				const float angle = -.9F + .6F * i;
				const RE::NiPoint3 radial{ std::sin(angle), 0, std::cos(angle) };
				test.history.Push({ center + radial * 25, center + radial * 95, test.hitTime + .08 * i / 3 });
			}
			test.history.Drain(true, [&](std::size_t i) { EmitTrailSegment(test, i); });
			FlushTrailEmission(test);
			logger::info("SSPP trail probe: queued {} windows through the weapon emitter at ({}, {}, {})", trailDiagnostics.queuedSegments, center.x, center.y, center.z);
		}
	}
	const auto epoch = trailActivationEpoch.load(std::memory_order_acquire);
	for (auto& slot : pendingTrailRequests) {
		if (slot.state.load(std::memory_order_acquire) != kActivationSlotReady)
			continue;
		const auto request = slot.request;
		slot.state.store(kActivationSlotEmpty, std::memory_order_release);
		if (request.epoch == epoch)
			ApplyWeaponTrailRequest(request);
	}
	for (auto& trail : activeWeaponTrails) {
		if (!trail.actor)
			continue;
		auto actor = trail.actor.get();
		if (!actor || !actor->Is3DLoaded() || actor->IsDisabled() || actor->IsDeleted() ||
			(firstPerson && actor.get() == globals::game::player)) {
			ReleaseWeaponTrail(trail);
			continue;
		}
		if (trail.weaponFormID) {
			const auto* equipped = actor->GetEquippedObject(trail.handIndex == 1);
			if (!equipped || equipped->GetFormID() != trail.weaponFormID) {
				ReleaseWeaponTrail(trail);
				continue;
			}
		}
		if (!actor->IsAttacking()) {
			trail.history.Drain(true, [&](std::size_t i) { EmitTrailSegment(trail, i); });
			FlushTrailEmission(trail);
			ReleaseWeaponTrail(trail);
			continue;
		}
		ResolvedBlade blade{};
		if (!ResolveBladeEndpoints(*actor, trail.handIndex, trail.weaponFormID, trail, blade)) {
			static_cast<ScreenSpacePhysicalParticles::WeaponBladeCache&>(trail) = {};
			trail.history = {};
			trail.pendingCurves.clear();
			trail.pendingDuration = 0;
			trail.emissionPhase = 0;
			continue;
		}
		const auto& h = trail.history;
		const bool discontinuity = blade.modelChanged || delta > .25F || !Util::IsFinite(blade.base) || !Util::IsFinite(blade.tip) || blade.base.GetDistance(blade.tip) < ScreenSpacePhysicalParticles::kMinimumBladeLength ||
		                           (h.count && (h.samples[h.count - 1].base.GetSquaredDistance(blade.base) > kMaximumEndpointStep * kMaximumEndpointStep ||
												   h.samples[h.count - 1].tip.GetSquaredDistance(blade.tip) > kMaximumEndpointStep * kMaximumEndpointStep));
		if (discontinuity) {
			trail.history = {};
			trail.pendingCurves.clear();
			trail.pendingDuration = 0;
			trail.emissionPhase = 0;
		}
		if (!Util::IsFinite(blade.base) || !Util::IsFinite(blade.tip) || blade.base.GetDistance(blade.tip) < ScreenSpacePhysicalParticles::kMinimumBladeLength)
			continue;
		trail.history.Push({ blade.base, blade.tip, trailTime });
		trail.history.Drain(false, [&](std::size_t i) { EmitTrailSegment(trail, i); });
		if (trail.emitting && trail.history.next < trail.history.count && trail.history.samples[trail.history.next].time >= trail.endTime) {
			FlushTrailEmission(trail);
			trail.emitting = false;
		}
		++trailDiagnostics.activeTrails;
	}
	trailDiagnostics.droppedActivations = droppedTrailActivations.load(std::memory_order_relaxed);
}

void PhysicalBlood::ResetWeaponTrails()
{
	trailActivationEpoch.fetch_add(1U, std::memory_order_acq_rel);
	for (auto& trail : activeWeaponTrails) ReleaseWeaponTrail(trail);
	for (auto& slot : pendingTrailRequests) {
		auto state = kActivationSlotReady;
		static_cast<void>(slot.state.compare_exchange_strong(state, kActivationSlotEmpty, std::memory_order_acq_rel, std::memory_order_relaxed));
	}
	trailCurves = {};
	trailSampleWallSeconds = Util::GetNowSecs();
	trailDiagnostics = {};
}

void PhysicalBlood::ObserveActorUpdate(RE::Actor* a_actor) noexcept
{
	if (!IsEnabled() || !hookWeaponTrailsEnabled.load(std::memory_order_acquire) ||
		!a_actor || !a_actor->IsAttacking()) {
		return;
	}
	for (std::size_t handIndex = 0; handIndex < kTrailHandCount; ++handIndex) {
		auto* equipped = a_actor->GetEquippedObject(handIndex == 1U);
		auto* weapon = equipped ? equipped->As<RE::TESObjectWEAP>() : nullptr;
		if (!weapon || !ScreenSpacePhysicalParticles::IsPhysicalMeleeWeapon(*weapon))
			continue;
		const auto weaponType = weapon->GetWeaponType();
		if (handIndex == 1U &&
			(weaponType == RE::WEAPON_TYPE::kTwoHandSword ||
				weaponType == RE::WEAPON_TYPE::kTwoHandAxe)) {
			continue;
		}
		static_cast<void>(QueueWeaponTrailRequest(
			*a_actor, weapon->GetFormID(), handIndex, false));
	}
}

void PhysicalBlood::EnsureTrailShaders()
{
	if (!trailNewbornCS) {
		trailNewbornCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodWeaponEmitterNewbornCS.hlsl",
			{}, "cs_5_0", "InitializeMain")));
	}
}

void PhysicalBlood::RefreshWeaponTrailActivationGate() noexcept
{
	const bool enabled = settings.enabled && settings.weaponTrailsEnabled &&
	                     settings.weaponTrailDropletsPerUnit > 0.0F &&
	                     settings.weaponTrailLength > 0.0F &&
	                     !trailShaderCompileFailed;
	hookWeaponTrailsEnabled.store(enabled, std::memory_order_release);
}

bool PhysicalBlood::TrailNewbornReady() const noexcept
{
	return IsEnabled() &&
	       sharedTrailNewbornInitializerID !=
	           ScreenSpacePhysicalParticles::Core::kInvalidRoute &&
	       sharedTrailFlyingTemplate !=
	           ScreenSpacePhysicalParticles::Core::kInvalidRoute &&
	       trailNewbornCB && trailNewbornCS && trailCurveBuffer;
}

void PhysicalBlood::DispatchTrailNewborn(
	const ScreenSpacePhysicalParticles::Core::NewbornInitializationContext& a_context)
{
	if (!TrailNewbornReady() || !a_context.context || !a_context.dispatchArguments)
		return;
	TrailNewbornCB constants{};
	constants.expectedInitializer = sharedTrailNewbornInitializerID;
	constants.velocityInheritance = std::clamp(
		settings.weaponTrailVelocityInheritance, 0.0F, 0.3F);
	constants.bladeBias = std::clamp(settings.weaponTrailBladeBias, -1.0F, 1.0F);
	constants.ribbonBreakTime = settings.ribbonBreakTime;
	constants.ribbonLifetime = MakeSharedDistribution(settings.ribbonLifetime);
	for (std::size_t i = 0; i < kTrailCurveCapacity; ++i) trailCurves[i].timing.w = static_cast<float>(trailTime - trailCurveTimes[i]);
	globals::d3d::context->UpdateSubresource(trailCurveBuffer->resource.get(), 0, nullptr, trailCurves.data(), 0, 0);
	trailNewbornCB->Update(constants);
	auto* context = a_context.context;
	ID3D11Buffer* featureConstants = trailNewbornCB->CB();
	context->CSSetConstantBuffers(0, 1, &a_context.frameConstants);
	context->CSSetConstantBuffers(1, 1, &a_context.collisionConstants);
	context->CSSetConstantBuffers(2, 1, &a_context.emitterConstants);
	context->CSSetConstantBuffers(3, 1, &a_context.lifecycleConstants);
	context->CSSetConstantBuffers(4, 1, &featureConstants);
	context->CSSetConstantBuffers(12, 1, &a_context.gamePerFrameConstants);
	ID3D11ShaderResourceView* srvs[11]{
		a_context.frameRequests,
		a_context.emissionChunks,
		a_context.freeIDs,
		a_context.particleTemplates,
		a_context.radialDepth,
		a_context.solidHeight,
		a_context.waterHeight,
		a_context.routeDescriptors,
		a_context.simulationProfiles,
		trailCurveBuffer->srv.get(),
		ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton().SRV()
	};
	context->CSSetShaderResources(0, 11, srvs);
	ID3D11UnorderedAccessView* uavs[8]{
		a_context.positionAge,
		a_context.velocityLifetime,
		a_context.appearance,
		a_context.metadata,
		a_context.contactData,
		a_context.routeArena,
		a_context.auxiliaryState,
		a_context.counters
	};
	context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
	context->CSSetShader(trailNewbornCS.get(), nullptr, 0);
	context->DispatchIndirect(
		a_context.dispatchArguments, a_context.dispatchArgumentOffset);
	ID3D11ShaderResourceView* nullSRVs[11]{};
	ID3D11UnorderedAccessView* nullUAVs[8]{};
	context->CSSetShaderResources(0, 11, nullSRVs);
	context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
}
