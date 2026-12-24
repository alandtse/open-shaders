#include "../Fields/WindField.h"
#include "../OrthographicHeightField.h"
#include "PhysicalLeaves.h"

#include "Features/Wind/Wind.h"
#include "Globals.h"
#include "RE/B/BSVisit.h"
#include "RE/G/GridCellArray.h"
#include "RE/M/Main.h"
#include "RE/T/TES.h"
#include "Utils/MathUtils.h"
#include "Utils/PerfUtils.h"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <filesystem>
#include <unordered_set>

namespace
{
	constexpr float kGroundCoverLifetimeSeconds = 600.0F;
	constexpr float kShedReferenceStrength = 1.2F;
	constexpr float kShedMinIntensity = 0.15F;
	constexpr float kShedMaxIntensity = 3.5F;
	constexpr float kShedCooldownSeconds = 8.0F;
	constexpr float kShedOverrideRatio = 1.5F;
	constexpr double kWindShedCooldownSeconds = 12.0;
	constexpr double kWindShedJitterSeconds = 6.0;
	constexpr float kWindShedThreshold = 0.45F;
	constexpr float kWindShedScale = 0.45F;
	constexpr float kWindShedMinIntensity = 0.08F;
	constexpr float kWindShedMaxIntensity = 0.65F;
	constexpr double kMaxDisturbanceAgeSeconds = 0.5;
	constexpr float kCrownMinimumHeightFraction = 0.45F;
	constexpr float kCrownMaximumSphereFraction = 0.75F;
	constexpr float kCanopyXYScale = 0.90F;
	constexpr float kCanopyZMinFraction = 0.30F;
	constexpr float kCanopyZMaxFraction = 0.85F;
	constexpr float kShedSpeedMin = 8.0F;
	constexpr float kShedSpeedMax = 24.0F;
	constexpr float kShedSpeedIntensityGain = 3.0F;
	constexpr float kShedAngleDegrees = 35.0F;
	constexpr float kShedAxisReferenceThreshold = 0.98F;
	constexpr float kBrushMinSpeed = 200.0F;
	constexpr float kBrushRadius = 175.0F;
	constexpr float kBrushIntensity = 0.12F;
	constexpr std::size_t kMaxPendingSheds = 32;
	constexpr std::string_view kAspenStemPrefix = "treeaspen0";
	constexpr double kMinimumShedWindowSeconds = 1.0e-2;
	constexpr double kMinimumShedStepSeconds = 1.0e-3;
	constexpr double kMinimumShedElapsedSeconds = 1.0 / 120.0;

	// The NIF bound box wraps trunk and branches, so sampling it puts leaves in open air.
	bool AccumulateCrownBounds(RE::NiAVObject* a_root, float a_trunkBaseZ, float a_height, const float3& a_outerMin, const float3& a_outerMax, float3& a_min, float3& a_max)
	{
		const float crownFloor = a_trunkBaseZ + a_height * kCrownMinimumHeightFraction;
		const float maximumSphereRadius = a_height * kCrownMaximumSphereFraction;
		bool found = false;
		RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geometry) {
			const auto& bound = a_geometry->worldBound;
			if (std::isfinite(bound.radius) && bound.radius > 0.0F && bound.radius <= maximumSphereRadius &&
				std::isfinite(bound.center.z) && bound.center.z >= crownFloor) {
				a_min = float3{ std::min(a_min.x, bound.center.x - bound.radius),
					std::min(a_min.y, bound.center.y - bound.radius),
					std::min(a_min.z, bound.center.z - bound.radius) };
				a_max = float3{ std::max(a_max.x, bound.center.x + bound.radius),
					std::max(a_max.y, bound.center.y + bound.radius),
					std::max(a_max.z, bound.center.z + bound.radius) };
				found = true;
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		if (found) {
			a_min.x = std::max(a_min.x, a_outerMin.x);
			a_min.y = std::max(a_min.y, a_outerMin.y);
			a_min.z = std::max(a_min.z, crownFloor);
			a_max.x = std::min(a_max.x, a_outerMax.x);
			a_max.y = std::min(a_max.y, a_outerMax.y);
			a_max.z = std::min(a_max.z, a_outerMax.z);
			found = a_max.x > a_min.x && a_max.y > a_min.y && a_max.z > a_min.z;
		}
		return found;
	}

	void OnTransientWindSource(const WindField::TransientWindSource& a_source, Wind::TransientWindSourceOwner)
	{
		globals::features::physicalLeaves.AddShedDisturbance(a_source.origin, a_source.strength, a_source.maxDistance);
	}
}

void PhysicalLeaves::InstallWindObserver() noexcept
{
	{
		std::lock_guard lock(shedMutex);
		pendingSheds.reserve(kMaxPendingSheds);
	}
	globals::features::wind.SetTransientWindSourceObserver(&OnTransientWindSource);
}

void PhysicalLeaves::RemoveWindObserver() noexcept
{
	globals::features::wind.SetTransientWindSourceObserver(nullptr);
}

void PhysicalLeaves::AddShedDisturbance(const float3& a_origin, float a_strength, float a_maxDistance) noexcept
{
	if (!Util::IsFinite(a_origin) || !Util::AreFinite(a_strength, a_maxDistance) || a_strength <= 0.0F)
		return;
	std::lock_guard lock(shedMutex);
	if (pendingSheds.size() >= kMaxPendingSheds)
		pendingSheds.erase(pendingSheds.begin());
	pendingSheds.push_back({ a_origin, a_strength, a_maxDistance,
		Util::GetNowSecs() });
}

void PhysicalLeaves::StopAspenEmitters()
{
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	for (const auto& emitter : aspenEmitters)
		if (emitter.handle.Valid())
			static_cast<void>(runtime.DestroyEmitter(emitter.handle));
	aspenEmitters.clear();
	aspenCells.clear();
	aspenCell = 0;
	aspenDirty = true;
}

void PhysicalLeaves::UpdateAspenEmitters()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	auto* player = globals::game::player;
	auto* cell = player ? player->GetParentCell() : nullptr;
	if (!settings.aspenEnabled || !cell || !cell->IsAttached()) {
		StopAspenEmitters();
		return;
	}
	if (!sharedConfigured || aspenParticleTemplate == kInvalidRoute || aspenEmissionProfile == kInvalidRoute)
		return;
	aspenCell = cell->GetFormID();
	std::array<RE::TESObjectCELL*, 9> active{ cell };
	std::size_t activeCount = 1;
	auto* tes = globals::game::tes;
	auto* coordinates = cell->IsExteriorCell() ? cell->GetCoordinates() : nullptr;
	if (coordinates && tes && tes->gridCells) {
		auto* grid = tes->gridCells;
		for (std::uint32_t x = 0; x < grid->length; ++x) {
			for (std::uint32_t y = 0; y < grid->length; ++y) {
				auto* candidate = grid->GetCell(x, y);
				if (!candidate || candidate == cell || !candidate->IsAttached() ||
					!candidate->IsExteriorCell() || candidate->GetRuntimeData().worldSpace != cell->GetRuntimeData().worldSpace)
					continue;
				auto* point = candidate->GetCoordinates();
				if (point && std::abs(point->cellX - coordinates->cellX) <= 1 &&
					std::abs(point->cellY - coordinates->cellY) <= 1 && activeCount < active.size())
					active[activeCount++] = candidate;
			}
		}
	}
	const bool reselect = RefreshAspenEmitters(active, activeCount);
	const auto position = player->GetPosition();
	const auto nowSeconds = Util::GetNowSecs();
	const auto selected = UpdateAspenEmitterSet(position, reselect, nowSeconds);
	UpdateAspenShedding(position, selected, cell, nowSeconds);
	aspenDirty = false;
}

float PhysicalLeaves::LeafRangeUnits() const
{
	return settings.leafRangeMeters * Util::Units::METERS_TO_GAME_UNIT;
}

bool PhysicalLeaves::RefreshAspenEmitters(const std::array<RE::TESObjectCELL*, 9>& a_active, std::size_t a_activeCount)
{
	using namespace ScreenSpacePhysicalParticles::Core;
	auto& runtime = ParticleRuntime::GetSingleton();
	const auto inGrid = [&](RE::FormID id) {
		return std::any_of(a_active.begin(), a_active.begin() + a_activeCount,
			[id](auto* entry) { return entry->GetFormID() == id; });
	};
	bool reselect = aspenDirty;
	reselect |= std::erase_if(aspenCells, [&](const AspenCell& entry) { return !inGrid(entry.id); }) != 0;
	for (std::size_t i = 0; i < a_activeCount; ++i) {
		const auto id = a_active[i]->GetFormID();
		if (std::none_of(aspenCells.begin(), aspenCells.end(),
				[id](const AspenCell& entry) { return entry.id == id; })) {
			aspenCells.push_back({ id, false });
			reselect = true;
		}
	}
	std::erase_if(aspenEmitters, [&](AspenEmitter& emitter) {
		const auto reference = emitter.reference.get();
		if (!inGrid(emitter.cellID) || !reference) {
			if (emitter.handle.Valid())
				static_cast<void>(runtime.DestroyEmitter(emitter.handle));
			reselect = true;
			return true;
		}
		return false;
	});
	std::array<RE::FormID, 9> pending{};
	std::size_t pendingCount = 0;
	for (std::size_t i = 0; i < a_activeCount; ++i) {
		auto* entry = a_active[i];
		auto* data = entry->GetRuntimeData().loadedData;
		if (data && data->cell3D && data->refsFullyLoaded &&
			std::any_of(aspenCells.begin(), aspenCells.end(), [&](const AspenCell& state) {
				return state.id == entry->GetFormID() && !state.scanned;
			}))
			pending[pendingCount++] = entry->GetFormID();
	}
	auto* worldRoot = RE::Main::WorldRootNode();
	if (pendingCount && worldRoot) {
		std::unordered_set<RE::FormID> seen;
		for (const auto& emitter : aspenEmitters)
			if (const auto reference = emitter.reference.get())
				seen.insert(reference->GetFormID());
		const auto initialCount = aspenEmitters.size();
		auto collect = [&](RE::NiAVObject* object) {
			using Result = RE::BSVisit::BSVisitControl;
			auto* reference = object->GetUserData();
			auto* parent = reference ? reference->GetParentCell() : nullptr;
			if (!parent || std::find(pending.begin(), pending.begin() + pendingCount, parent->GetFormID()) == pending.begin() + pendingCount ||
				!seen.insert(reference->GetFormID()).second)
				return Result::kContinue;
			auto* root = reference->Get3D();
			auto* base = reference->GetBaseObject();
			if (!root || !base)
				return Result::kContinue;
			const auto* model = base->As<RE::TESModel>();
			if (!model || !model->GetModel())
				return Result::kContinue;
			const auto name = Util::ToLowerAscii(std::filesystem::path(model->GetModel()).stem().string());
			if (!name.starts_with(kAspenStemPrefix))
				return Result::kContinue;
			const auto& transform = root->world;
			const auto& bounds = base->boundData;
			if (!std::isfinite(transform.scale) || transform.scale <= 0 ||
				bounds.boundMin.x >= bounds.boundMax.x || bounds.boundMin.y >= bounds.boundMax.y ||
				bounds.boundMin.z >= bounds.boundMax.z)
				return Result::kContinue;
			EmitterDesc desc{};
			desc.boundsMin = float3{ FLT_MAX, FLT_MAX, FLT_MAX };
			desc.boundsMax = float3{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
			for (unsigned corner = 0; corner < 8; ++corner) {
				const auto point = transform * RE::NiPoint3{
					float(corner & 1 ? bounds.boundMax.x : bounds.boundMin.x),
					float(corner & 2 ? bounds.boundMax.y : bounds.boundMin.y),
					float(corner & 4 ? bounds.boundMax.z : bounds.boundMin.z)
				};
				if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z))
					return Result::kContinue;
				desc.boundsMin = float3{ std::min(desc.boundsMin.x, point.x), std::min(desc.boundsMin.y, point.y), std::min(desc.boundsMin.z, point.z) };
				desc.boundsMax = float3{ std::max(desc.boundsMax.x, point.x), std::max(desc.boundsMax.y, point.y), std::max(desc.boundsMax.z, point.z) };
			}
			desc.origin = float3{ (desc.boundsMin.x + desc.boundsMax.x) * 0.5F,
				(desc.boundsMin.y + desc.boundsMax.y) * 0.5F, (desc.boundsMin.z + desc.boundsMax.z) * 0.5F };
			const float trunkBaseZ = desc.boundsMin.z;
			const float treeHeight = desc.boundsMax.z - desc.boundsMin.z;
			float3 crownMin{ FLT_MAX, FLT_MAX, FLT_MAX };
			float3 crownMax{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
			if (AccumulateCrownBounds(root, trunkBaseZ, treeHeight, desc.boundsMin, desc.boundsMax, crownMin, crownMax)) {
				desc.crownMin = crownMin;
				desc.crownMax = crownMax;
			} else {
				desc.crownMin = desc.boundsMin;
				desc.crownMax = desc.boundsMax;
			}
			desc.forward = float3{ 0, 0, -1 };
			desc.right = float3{ 1, 0, 0 };
			desc.vertical = float3{ 0, 1, 0 };
			desc.particleTemplate = aspenParticleTemplate;
			desc.emissionProfile = aspenEmissionProfile;
			desc.ownerFeature = sharedOwnerFeature;
			desc.seed = reference->GetFormID();
			const float heightScale = treeHeight / 1024.0F;
			desc.boundsMin = desc.crownMin;
			desc.boundsMax = desc.crownMax;
			desc.particlesPerSecond = settings.leavesPerSecond * heightScale;
			desc.priority = 50;
			aspenEmitters.push_back({ reference->GetHandle(), {}, desc, heightScale, parent->GetFormID() });
			return Result::kContinue;
		};
		RE::BSVisit::TraverseScenegraphObjects(worldRoot, collect);
		for (auto& state : aspenCells) {
			if (std::find(pending.begin(), pending.begin() + pendingCount, state.id) == pending.begin() + pendingCount)
				continue;
			state.scanned = true;
		}
		reselect = true;
		logger::info("[PhysicalLeaves] Aspen discovery: center={:08X} cells={} newTrees={} knownTrees={} emitterCap={} leafCap={}",
			aspenCell, aspenCells.size(), aspenEmitters.size() - initialCount, aspenEmitters.size(), settings.maximumAspens, settings.maximumLeaves);
	}
	return reselect;
}

std::size_t PhysicalLeaves::UpdateAspenEmitterSet(const RE::NiPoint3& a_position, bool a_reselect, double a_nowSeconds)
{
	using namespace ScreenSpacePhysicalParticles::Core;
	auto& runtime = ParticleRuntime::GetSingleton();
	const auto& position = a_position;
	const auto nowSeconds = a_nowSeconds;
	const auto horizontalDistanceSquared = [&](const AspenEmitter& emitter) {
		const float dx = emitter.desc.origin.x - position.x;
		const float dy = emitter.desc.origin.y - position.y;
		return dx * dx + dy * dy;
	};
	const auto moved = position - aspenSelectionPosition;
	if (a_reselect || moved.x * moved.x + moved.y * moved.y >= 256.0F * 256.0F) {
		aspenSelectionPosition = position;
		std::sort(aspenEmitters.begin(), aspenEmitters.end(), [&](const AspenEmitter& a, const AspenEmitter& b) {
			const float da = horizontalDistanceSquared(a), db = horizontalDistanceSquared(b);
			return da != db ? da < db : a.desc.seed < b.desc.seed;
		});
	}
	const float range = LeafRangeUnits();
	const float rangeSquared = range * range;
	const float retireRadius = std::max(
		range * kRetireRangeScale,
		ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton().HalfExtent());
	const float retireRadiusSquared = retireRadius * retireRadius;
	std::erase_if(groundCoverTimes, [&](const auto& entry) {
		const auto& record = entry.second;
		if (nowSeconds - record.seconds >= kGroundCoverLifetimeSeconds)
			return true;
		const float dx = record.origin.x - position.x;
		const float dy = record.origin.y - position.y;
		return dx * dx + dy * dy > retireRadiusSquared;
	});
	// The sort is refreshed only after the player moves, so range is tested against the current position.
	const auto inRangeEnd = std::stable_partition(aspenEmitters.begin(), aspenEmitters.end(),
		[&](const AspenEmitter& emitter) { return horizontalDistanceSquared(emitter) <= rangeSquared; });
	const auto selected = std::min(static_cast<std::size_t>(inRangeEnd - aspenEmitters.begin()), std::size_t(settings.maximumAspens));
	for (std::size_t i = selected; i < aspenEmitters.size(); ++i) {
		auto& emitter = aspenEmitters[i];
		if (emitter.handle.Valid() && runtime.DestroyEmitter(emitter.handle))
			emitter.handle = {};
	}
	for (std::size_t i = 0; i < selected; ++i) {
		auto& emitter = aspenEmitters[i];
		if (settings.continuousFall) {
			emitter.desc.particlesPerSecond = settings.leavesPerSecond * emitter.heightScale;
			if (emitter.handle.Valid() && aspenDirty && !runtime.UpdateEmitter(emitter.handle, emitter.desc))
				emitter.handle = {};
			if (!emitter.handle.Valid())
				emitter.handle = runtime.CreateEmitter(emitter.desc);
		} else if (emitter.handle.Valid() && runtime.DestroyEmitter(emitter.handle)) {
			emitter.handle = {};
		}
		if (emitter.historyPending)
			emitter.historyPending = !QueueCanopyHistory(emitter, position);
	}
	return selected;
}

void PhysicalLeaves::UpdateAspenShedding(const RE::NiPoint3& a_position, std::size_t a_selected, const RE::TESObjectCELL* a_cell, double a_nowSeconds)
{
	using namespace ScreenSpacePhysicalParticles::Core;
	if (!settings.eventShedding) {
		for (auto& emitter : aspenEmitters)
			emitter.shedRemainingCount = 0U;
		lastPlayerSampleSeconds = -1.0;
		std::lock_guard lock(shedMutex);
		pendingSheds.clear();
		return;
	}
	const auto& position = a_position;
	const auto selected = a_selected;
	const auto* cell = a_cell;
	const auto nowSeconds = a_nowSeconds;
	const auto shedTree = [&](AspenEmitter& a_emitter, const float3& a_awayDirection, float a_intensity) {
		const bool inCooldown = nowSeconds - a_emitter.lastShedSeconds < kShedCooldownSeconds;
		const bool strongOverride = a_intensity > a_emitter.lastShedIntensity * kShedOverrideRatio;
		if (settings.shedLeavesPerTree == 0U || (inCooldown && !strongOverride))
			return;
		if (a_emitter.shedRemainingCount > 0U && !strongOverride)
			return;
		const float shedCount = std::ceil(static_cast<float>(settings.shedLeavesPerTree) * a_emitter.heightScale * a_intensity);
		const auto requestedCount = static_cast<std::uint32_t>(std::clamp(shedCount, 1.0F, static_cast<float>(EffectiveMaximumLeaves())));
		const std::uint32_t totalCount = strongOverride && a_emitter.shedRemainingCount > 0U ?
		                                     std::max(a_emitter.shedRemainingCount, requestedCount) :
		                                     requestedCount;
		a_emitter.lastShedSeconds = nowSeconds;
		a_emitter.lastShedIntensity = a_intensity;
		a_emitter.shedWindowStartSeconds = nowSeconds;
		a_emitter.shedWindowEndSeconds = nowSeconds + std::max(static_cast<double>(settings.shedWindowSeconds), kMinimumShedWindowSeconds);
		a_emitter.shedLastStepSeconds = nowSeconds;
		a_emitter.shedAwayDirection = a_awayDirection;
		a_emitter.shedIntensity = a_intensity;
		a_emitter.shedRemainingCount = totalCount;
	};
	std::vector<ShedDisturbance> disturbances;
	const float range = LeafRangeUnits();
	{
		std::lock_guard lock(shedMutex);
		if (!pendingSheds.empty()) {
			disturbances.swap(pendingSheds);
			pendingSheds.reserve(kMaxPendingSheds);
		}
	}
	for (const auto& disturbance : disturbances) {
		if (nowSeconds - disturbance.seconds > kMaxDisturbanceAgeSeconds)
			continue;
		const float reach = std::min(disturbance.maxDistance, range);
		for (std::size_t i = 0; i < selected; ++i) {
			auto& emitter = aspenEmitters[i];
			const float dx = emitter.desc.origin.x - disturbance.origin.x;
			const float dy = emitter.desc.origin.y - disturbance.origin.y;
			const float distance = std::sqrt(dx * dx + dy * dy);
			if (distance >= reach)
				continue;
			const float intensity = std::clamp(disturbance.strength / kShedReferenceStrength, kShedMinIntensity, kShedMaxIntensity) * std::sqrt(1.0F - distance / reach);
			shedTree(emitter, { dx, dy, 0.0F }, intensity);
		}
	}
	if (lastPlayerSampleSeconds >= 0.0) {
		const double elapsed = nowSeconds - lastPlayerSampleSeconds;
		if (elapsed > 0.0) {
			const float dx = position.x - lastPlayerPosition.x;
			const float dy = position.y - lastPlayerPosition.y;
			const float speed = std::sqrt(dx * dx + dy * dy) / static_cast<float>(elapsed);
			if (speed >= kBrushMinSpeed) {
				for (std::size_t i = 0; i < selected; ++i) {
					auto& emitter = aspenEmitters[i];
					const float tx = emitter.desc.origin.x - position.x;
					const float ty = emitter.desc.origin.y - position.y;
					if (tx * tx + ty * ty < kBrushRadius * kBrushRadius)
						shedTree(emitter, { tx, ty, 0.0F }, kBrushIntensity);
				}
			}
		}
	}
	if (selected > 0U && cell->IsExteriorCell()) {
		const auto& wind = globals::features::wind;
		std::vector<float3> positions;
		std::vector<Wind::PublishedWindSample> samples;
		bool sampledWind = false;
		if (wind.loaded) {
			positions.resize(selected);
			for (std::size_t i = 0; i < selected; ++i)
				positions[i] = float3{ aspenEmitters[i].desc.origin.x, aspenEmitters[i].desc.origin.y, aspenEmitters[i].desc.crownMax.z };
			samples.resize(selected);
			sampledWind = wind.SamplePublishedWind(positions, samples);
		}
		float fallbackSpeed = 0.0F;
		float3 fallbackDirection{};
		if (!sampledWind) {
			if (const auto* sky = globals::game::sky; sky && std::isfinite(sky->windSpeed) && std::isfinite(sky->windAngle)) {
				fallbackSpeed = std::clamp(sky->windSpeed, 0.0F, 1.0F);
				fallbackDirection = float3{ std::cos(sky->windAngle), std::sin(sky->windAngle), 0.0F };
			}
		}
		for (std::size_t i = 0; i < selected; ++i) {
			auto& emitter = aspenEmitters[i];
			const float3 windVelocity = sampledWind ?
			                                float3{ samples[i].baseVelocity.x + samples[i].gustVelocity.x,
												samples[i].baseVelocity.y + samples[i].gustVelocity.y, 0.0F } :
			                                fallbackDirection * fallbackSpeed;
			const float windSpeed = std::hypot(windVelocity.x, windVelocity.y);
			if (windSpeed < kWindShedThreshold)
				continue;
			const double jitter = static_cast<double>((emitter.desc.seed * 2654435761U) % 100U) / 100.0 * kWindShedJitterSeconds;
			if (nowSeconds - emitter.lastShedSeconds < kWindShedCooldownSeconds + jitter)
				continue;
			const float intensity = std::clamp((windSpeed - kWindShedThreshold) * kWindShedScale,
				kWindShedMinIntensity, kWindShedMaxIntensity);
			shedTree(emitter, windVelocity, intensity);
		}
	}
	for (std::size_t i = 0; i < selected; ++i) {
		auto& emitter = aspenEmitters[i];
		if (emitter.shedRemainingCount == 0U)
			continue;
		const bool windowEnded = nowSeconds >= emitter.shedWindowEndSeconds;
		std::uint32_t emitCount = emitter.shedRemainingCount;
		if (!windowEnded) {
			const double remainingWindow = std::max(emitter.shedWindowEndSeconds - emitter.shedLastStepSeconds, kMinimumShedStepSeconds);
			const double stepElapsed = std::max(nowSeconds - emitter.shedLastStepSeconds, kMinimumShedElapsedSeconds);
			const double fraction = std::clamp(stepElapsed / remainingWindow, 0.0, 1.0);
			emitCount = static_cast<std::uint32_t>(std::ceil(static_cast<double>(emitter.shedRemainingCount) * fraction));
			emitCount = std::clamp(emitCount, 1U, emitter.shedRemainingCount);
		}
		emitter.shedLastStepSeconds = nowSeconds;
		if (QueueCanopyShower(emitter, emitter.shedAwayDirection, emitter.shedIntensity, emitCount))
			emitter.shedRemainingCount -= emitCount;
		if (windowEnded)
			emitter.shedRemainingCount = 0U;
	}
	lastPlayerPosition = float3{ position.x, position.y, position.z };
	lastPlayerSampleSeconds = nowSeconds;
}

bool PhysicalLeaves::QueueCanopyHistory(const AspenEmitter& a_tree, const RE::NiPoint3& a_playerPosition)
{
	using namespace ScreenSpacePhysicalParticles::Core;
	const auto& a_emitter = a_tree.desc;
	if (canopyHistoryTemplate == kInvalidRoute)
		return true;
	const auto now = Util::GetNowSecs();
	const auto groundCover = groundCoverTimes.find(a_emitter.seed);
	if (groundCover != groundCoverTimes.end() && now - groundCover->second.seconds < kGroundCoverLifetimeSeconds)
		return true;
	float count = static_cast<float>(settings.groundLeavesPerTree) * a_tree.heightScale;
	const auto groundCount = static_cast<std::uint32_t>(std::min(std::ceil(count), float(EffectiveMaximumLeaves())));
	if (groundCount == 0U)
		return true;
	auto& height = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
	const auto covers = [&](float a_centerX, float a_centerY, float a_margin) {
		const float reachX = height.HalfExtent() + a_emitter.boundsMax.x - a_emitter.boundsMin.x - a_margin;
		const float reachY = height.HalfExtent() + a_emitter.boundsMax.y - a_emitter.boundsMin.y - a_margin;
		return std::abs(a_emitter.origin.x - a_centerX) <= reachX && std::abs(a_emitter.origin.y - a_centerY) <= reachY;
	};
	if (!height.Ready()) {
		// A capture centers up to one step away from the player, so leave that margin or the request could repeat forever.
		if (covers(a_playerPosition.x, a_playerPosition.y, height.CenterStep()))
			height.RequestCapture();
		return false;
	}
	if (!covers(height.Center().x, height.Center().y, 0.0F))
		return false;
	BurstRequestGPU request{};
	request.origin = a_emitter.origin;
	request.seed = a_emitter.seed;
	request.payloadID = a_emitter.payloadID;
	request.count = groundCount;
	request.particleTemplate = canopyHistoryTemplate;
	request.ownerFeature = sharedOwnerFeature;
	request.priority = a_emitter.priority;
	request.spawnBoundsMin = a_emitter.boundsMin;
	request.spawnBoundsMax = a_emitter.boundsMax;
	request.spawnBoundsMin.x = std::lerp(a_emitter.origin.x, a_emitter.crownMin.x, 0.5F);
	request.spawnBoundsMin.y = std::lerp(a_emitter.origin.y, a_emitter.crownMin.y, 0.5F);
	request.spawnBoundsMax.x = std::lerp(a_emitter.origin.x, a_emitter.crownMax.x, 0.5F);
	request.spawnBoundsMax.y = std::lerp(a_emitter.origin.y, a_emitter.crownMax.y, 0.5F);
	request.spawnShape = static_cast<std::uint32_t>(EmitterShape::kCanopy);
	request.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kProjectToWorldSolid);
	request.lifetime = { { kGroundCoverLifetimeSeconds, kGroundCoverLifetimeSeconds }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
	request.radius = { { settings.particleSize * kRadiusVariationMinimum, settings.particleSize * kRadiusVariationMaximum }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };
	request.opacity = { { 1, 1 }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
	if (!ParticleRuntime::GetSingleton().QueueBurst(request))
		return false;
	groundCoverTimes[a_emitter.seed] = { now, a_emitter.origin };
	canopyHistoryRequested += request.count;
	return true;
}

bool PhysicalLeaves::QueueCanopyShower(const AspenEmitter& a_emitter, const float3& a_awayDirection, float a_intensity, std::uint32_t a_count)
{
	using namespace ScreenSpacePhysicalParticles::Core;
	if (!sharedConfigured || aspenParticleTemplate == kInvalidRoute || a_count == 0U)
		return false;
	BurstRequestGPU request{};
	request.origin = a_emitter.desc.origin;
	request.seed = a_emitter.desc.seed ^ (a_emitter.shedRemainingCount * 0x9E3779B9U);
	request.count = std::min(a_count, EffectiveMaximumLeaves());
	request.particleTemplate = aspenParticleTemplate;
	request.ownerFeature = sharedOwnerFeature;
	request.priority = a_emitter.desc.priority;
	request.spawnBoundsMin.x = std::lerp(a_emitter.desc.origin.x, a_emitter.desc.crownMin.x, kCanopyXYScale);
	request.spawnBoundsMin.y = std::lerp(a_emitter.desc.origin.y, a_emitter.desc.crownMin.y, kCanopyXYScale);
	request.spawnBoundsMax.x = std::lerp(a_emitter.desc.origin.x, a_emitter.desc.crownMax.x, kCanopyXYScale);
	request.spawnBoundsMax.y = std::lerp(a_emitter.desc.origin.y, a_emitter.desc.crownMax.y, kCanopyXYScale);
	request.spawnBoundsMin.z = std::lerp(a_emitter.desc.crownMin.z, a_emitter.desc.crownMax.z, kCanopyZMinFraction);
	request.spawnBoundsMax.z = std::lerp(a_emitter.desc.crownMin.z, a_emitter.desc.crownMax.z, kCanopyZMaxFraction);
	request.spawnShape = static_cast<std::uint32_t>(EmitterShape::kCanopy);
	request.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kDirect);
	const float shedLifetime = std::min(settings.shedLifetimeSeconds, settings.particleLifetime);
	request.lifetime = { { shedLifetime, shedLifetime }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
	request.radius = { { settings.particleSize * kRadiusVariationMinimum, settings.particleSize * kRadiusVariationMaximum }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };
	request.opacity = { { 1, 1 }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
	const float speedScale = 1.0F + a_intensity * kShedSpeedIntensityGain;
	request.initialSpeed = { { kShedSpeedMin * speedScale, kShedSpeedMax * speedScale }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };
	request.horizontalAngleDegrees = { { -kShedAngleDegrees, kShedAngleDegrees }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };
	request.verticalAngleDegrees = request.horizontalAngleDegrees;
	float3 forward = Util::SafeNormalize({ a_awayDirection.x, a_awayDirection.y, 0.0F });
	if (forward.LengthSquared() <= 0.0F)
		forward = float3{ 0.0F, 0.0F, -1.0F };
	const float3 referenceUp = std::abs(forward.z) > kShedAxisReferenceThreshold ?
	                               float3{ 0.0F, 1.0F, 0.0F } :
	                               float3{ 0.0F, 0.0F, 1.0F };
	request.forward = forward;
	request.right = Util::SafeNormalize(forward.Cross(referenceUp));
	request.vertical = Util::SafeNormalize(request.right.Cross(forward));
	return ParticleRuntime::GetSingleton().QueueBurst(request);
}
