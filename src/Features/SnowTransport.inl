#include "GpuPass.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/MathUtils.h"
#include "Features/ElevatedSnowSources.h"
#include "Features/SnowDeformation.h"
namespace SnowTransport
{
	using namespace ScreenSpacePhysicalParticles::Core;
	static constexpr float powderLight = 1.55f, windStretch = 1.95f, clearanceUnits = 3.f;
	static constexpr float driftSize = 1, driftOpacity = 1, driftTime = 1;
	static constexpr float driftLifeMin = .74f, driftLifeMax = 1.32f, driftLifeStormCut = .14f;
	static constexpr float driftRadiusMin = .68f, driftRadiusMax = 1.37f;
	static constexpr float driftOpacityMin = .5f, driftOpacityMax = .86f;
	static constexpr bool skyFlakes = true;
	static constexpr int wispPercent = 10;
	void renderParams(uint32_t* out, float a, float b)
	{
		constexpr float tuningScale = 1000.f, sizeScale = 50.f;
		constexpr float tuningMax = 4095.f, sizeMax = 1023.f, driftMax = 2047.f;
		constexpr unsigned sizeLowShift = 12, sizeHighShift = 22, wispShift = 12, driftScaleShift = 20, skyFlakesShift = 31;
		constexpr int maxWispPercent = 30;
		auto pack = [](float x, float scale, float limit) {
			return uint32_t(std::clamp(x * scale, 0.f, limit) + .5f);
		};
		out[0] = pack(powderLight, tuningScale, tuningMax) | (pack(std::min(a, b), sizeScale, sizeMax) << sizeLowShift) | (pack(std::max(a, b), sizeScale, sizeMax) << sizeHighShift);
		out[1] = pack(windStretch, tuningScale, tuningMax) | (uint32_t(std::clamp(wispPercent, 0, maxWispPercent)) << wispShift) |
		         (pack(driftSize, tuningScale, driftMax) << driftScaleShift) | (skyFlakes ? (1u << skyFlakesShift) : 0u);
	}
	bool available()
	{
		return globals::features::physicalSnow.loaded && globals::features::snowDeformation.loaded;
	}

	static Options options;
	static bool ready = false, groundReady = false, groundSnowNear = false;
	static bool snowing = false, driftActive = false;
	static constexpr float driftDensity = 1, sensitivity = 1;
	static float credit = 0, windIntensity = 0;
	static uint32_t driftOwner = kInvalidRoute, driftTemplate = kInvalidRoute, sequence = 0;
	static constexpr int driftBudget = 4096;
	static constexpr uint32_t burstPriority = 1u;
	static constexpr float collisionRuleRadiusScale = .05f;
	void setSnowing(bool value) { snowing = value; }
	static float clockTime = 0;
	static uint32_t worldID = 0, stampFrame = ~0u, renderFrame = ~0u, serial = 0;
	namespace LocalWind
	{
		static constexpr float shelter = 1.f, boost = 1.f, wake = 1.f;
		static std::array<float, 4> params()
		{
			return { shelter, boost, wake, clockTime };
		}
	}
	namespace DriftProfile
	{
		static constexpr float dragCoefficient = .6f;
		static constexpr float massPerArea = .28f;
		static constexpr float materialDensity = 120.f;
		static constexpr float variation = .35f;
		static constexpr float surfaceOffset = .1f;
		static constexpr float fallSpeed = 16.f;
		static constexpr float windInfluence = .76f;
		static constexpr float flutterStrength = .13f;
		static constexpr float flutterFrequency = 1.2f;
	}
	namespace Loft
	{
		static ElevatedSnow::Cache cache;
		static constexpr float gain = 1;
		static ElevatedSnow::Flow flow;
		static constexpr int budget = 2048;
		static constexpr float gravityAcceleration = -260.f;
		static constexpr float dragCoefficient = .92f;
		static constexpr float massPerArea = .19f;
		static constexpr float variation = .24f;
		static constexpr float flutterStrength = .12f;
		static uint32_t feature = kInvalidRoute, kind = kInvalidRoute;
		static bool active = false;
		static void reset()
		{
			cache.clear();
			flow = {};
		}
	}

	inline float severeSnow(float precipitation, float wind)
	{
		constexpr float onsetDensity = 2.5f, densityRange = 3.5f;
		constexpr float onsetWind = .48f, windRange = .4f;
		return Util::Smoothstep(0.f, 1.f, (precipitation - onsetDensity) / densityRange) *
		       Util::Smoothstep(0.f, 1.f, (wind - onsetWind) / windRange);
	}
	inline float stormEnvelope(float current, float target, float dt)
	{
		constexpr float riseSeconds = .55f, decaySeconds = 4.f;
		const float tau = target > current ? riseSeconds : decaySeconds;
		return std::lerp(current, target, 1.f - std::exp(-std::clamp(dt, 0.f, ElevatedSnow::maxStepSeconds) / tau));
	}
	static float blizzard = 0, precipitation = 0;
	static float weatherDensity(RE::TESWeather* weather)
	{
		using Data = RE::BGSShaderParticleGeometryData;
		auto* rain = weather ? weather->precipitationData : nullptr;
		if (!rain)
			return 0;
		const auto count = globals::game::isVR ? rain->GetVRRuntimeData().data.size() : rain->GetRuntimeData().data.size();
		if (count <= unsigned(Data::DataID::kParticleType) || count <= unsigned(Data::DataID::kParticleDensity))
			return 0;
		if (rain->GetSettingValue(Data::DataID::kParticleType).i != unsigned(Data::ParticleType::kSnow))
			return 0;
		constexpr float maxWeatherDensity = 12.f;
		float raw = rain->GetSettingValue(Data::DataID::kParticleDensity).f;
		return std::isfinite(raw) ? std::clamp(raw, 0.f, maxWeatherDensity) : 0.f;
	}
	static bool created(HRESULT hr, const char* operation)
	{
		if (FAILED(hr))
			logger::error("[PhysicalSnow] {} failed ({:#x})", operation, uint32_t(hr));
		return SUCCEEDED(hr);
	}
	struct Surface
	{
		struct alignas(16) Params
		{
			float x, y;
			int bx, by;
			uint32_t storm, blanket, fine, valid;
			float cx, cy, scale, bias;
			float lift, flat, originX, originY;
			std::array<float, 4> wind{};
		} params{};
		winrt::com_ptr<ID3D11Buffer> cb;
		ID3D11ShaderResourceView* views[kViewCount]{};
		ID3D11ShaderResourceView* land{};
		bool allocationReported = false;
		ID3D11SamplerState* sampler{};
		bool IsReady() const { return cb != nullptr; }
		void SetupResources()
		{
			if (cb || !globals::d3d::device)
				return;
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = sizeof(Params);
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			const auto hr = globals::d3d::device->CreateBuffer(&desc, nullptr, cb.put());
			if (!allocationReported)
				created(hr, "CreateBuffer (snow surface)");
			allocationReported = FAILED(hr);
			if (cb)
				Util::SetResourceName(cb.get(), "PhysicalSnow::Surface");
		}
	};
	static Surface surface;
	/** Snowbanks stay as they are while the runtime rests away from snow and until its captures and wind are back. */
	static bool banksHeld()
	{
		const auto& wind = ScreenSpacePhysicalParticles::WindField::GetSingleton();
		return surface.params.valid && wind.settings.enabled &&
		       !(wind.Ready() && ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton().Ready());
	}
#include "Features/SnowRedistribution.inl"
#include "Features/ElevatedSurvey.inl"
	static_assert(sizeof(Surface::Params) == 80);
	void bindWind(ID3D11DeviceContext* dc)
	{
		if (!surface.cb) {
			ID3D11Buffer* empty = nullptr;
			dc->CSSetConstantBuffers(kBufferSlot, 1, &empty);
			return;
		}
		surface.params.wind = LocalWind::params();
		auto* buffer = surface.cb.get();
		dc->UpdateSubresource(buffer, 0, nullptr, &surface.params, 0, 0);
		dc->CSSetConstantBuffers(kBufferSlot, 1, &buffer);
	}
	void bind(ID3D11DeviceContext* dc)
	{
		bindWind(dc);
		if (!surface.cb)
			return;
		if (surface.params.valid && stampFrame == globals::state->frameCountAtomic.load()) {
			dc->CSSetShaderResources(kViewSlot, kViewCount, surface.views);
			dc->CSSetSamplers(kSamplerSlot, 1, &surface.sampler);
		}
		ScreenSpacePhysicalParticles::WindField::GetSingleton().BindSimulation(dc);
	}
	void setup(uint32_t renderClass)
	{
		auto& rt = ParticleRuntime::GetSingleton();
		driftTemplate = driftOwner = kInvalidRoute;
		Loft::reset();
		Loft::feature = Loft::kind = kInvalidRoute;
		Loft::active = false;
		if (renderClass == kInvalidRoute)
			return;
		surface.SetupResources();
		SimulationProfileGPU sim{};
		sim.aerodynamicDragCoefficient = DriftProfile::dragCoefficient;
		sim.massPerArea = DriftProfile::massPerArea;
		sim.materialDensity = DriftProfile::materialDensity;
		sim.aerodynamicVariation = DriftProfile::variation;
		sim.surfaceOffset = DriftProfile::surfaceOffset;
		sim.collisionMask = uint32_t(CollisionChannel::kWorldSolid) | uint32_t(CollisionChannel::kWater);
		sim.queryPolicy = uint32_t(CollisionQueryPolicy::kSolidHeightField) | uint32_t(CollisionQueryPolicy::kWaterHeightField) | uint32_t(CollisionQueryPolicy::kRadialDepth);
		sim.simulationClass = uint32_t(SimulationClass::kWorldWater);
		CollisionRuleGPU rule{};
		rule.response = uint32_t(CollisionResponse::kKill);
		rule.collisionRadiusScale = collisionRuleRadiusScale;
		ParticleTemplateGPU pt{};
		pt.renderClass = renderClass;
		pt.lifecyclePhase = uint32_t(LifecyclePhase::kDynamic);
		pt.spawnPlacement = uint32_t(SpawnPlacement::kDirect);
		driftOwner = rt.RegisterFeature("SnowTransport.Drift");
		if (driftOwner == kInvalidRoute || !rt.SetFeatureLiveParticleBudget(driftOwner, uint32_t(driftBudget)))
			return;
		sim.acceleration = float3{ 0, 0, 0 };
		sim.fallSpeed = DriftProfile::fallSpeed;
		sim.windInfluence = DriftProfile::windInfluence;
		sim.flutterStrength = DriftProfile::flutterStrength;
		sim.flutterFrequency = DriftProfile::flutterFrequency;
		auto driftProfile = rt.RegisterSimulationProfile("SnowTransport.Drift", sim);
		if (driftProfile == kInvalidRoute)
			return;
		rt.SetCollisionRule(driftProfile, CollisionChannel::kWorldSolid, rule);
		rt.SetCollisionRule(driftProfile, CollisionChannel::kWater, rule);
		pt.simulationProfile = driftProfile;
		driftTemplate = rt.RegisterParticleTemplate("SnowTransport.Drift", pt);
		Loft::feature = rt.RegisterFeature("SnowTransport.Elevated");
		if (Loft::feature == kInvalidRoute || !rt.SetFeatureLiveParticleBudget(Loft::feature, uint32_t(Loft::budget))) {
			logger::error("[PhysicalSnow] Failed to initialise elevated feature registration");
			return;
		}
		// Quadratic aerodynamic drag plus gravity, with the uncapped overhead field as an extra collider.
		sim.fallSpeed = 0;
		sim.acceleration = float3{ 0, 0, Loft::gravityAcceleration };
		sim.aerodynamicDragCoefficient = Loft::dragCoefficient;
		sim.massPerArea = Loft::massPerArea;
		sim.aerodynamicVariation = Loft::variation;
		sim.flutterStrength = Loft::flutterStrength;
		sim.queryPolicy |= uint32_t(CollisionQueryPolicy::kOverheadHeightField);
		auto elevatedProfile = rt.RegisterSimulationProfile("SnowTransport.Elevated", sim);
		if (elevatedProfile == kInvalidRoute) {
			logger::error("[PhysicalSnow] Failed to initialise elevated profile registration");
			return;
		}
		rt.SetCollisionRule(elevatedProfile, CollisionChannel::kWorldSolid, rule);
		rt.SetCollisionRule(elevatedProfile, CollisionChannel::kWater, rule);
		pt.simulationProfile = elevatedProfile;
		Loft::kind = rt.RegisterParticleTemplate("SnowTransport.Elevated", pt);
	}
	void resetElevated() { Loft::reset(); }
	void renderer(bool value)
	{
		ready = value;
		renderFrame = globals::state->frameCountAtomic.load();
	}
	void begin(uint32_t world, bool snowNear, float x, float y, int bx, int by, ID3D11ShaderResourceView* blanket, ID3D11ShaderResourceView* fine, ID3D11ShaderResourceView* land, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, ID3D11ShaderResourceView* topology, ID3D11SamplerState* sampler)
	{
		if (worldID != world) {
			Loft::reset();
			if (Loft::feature != kInvalidRoute)
				(void)ParticleRuntime::GetSingleton().RequestFeatureDrain(Loft::feature);
			worldID = world;
			credit = 0;
			if (driftOwner != kInvalidRoute)
				(void)ParticleRuntime::GetSingleton().RequestFeatureDrain(driftOwner);
		}
		stampFrame = globals::state->frameCountAtomic.load();
		groundSnowNear = snowNear;
		const auto& sd = globals::features::snowDeformation;
		const auto v = sd.GetSurfaceView();
		surface.params = { x, y, bx, by, 0, uint32_t(blanket != nullptr), uint32_t(fine != nullptr), 0,
			v.blanketCentreX, v.blanketCentreY, v.blanketFadeScale, v.blanketFadeBias,
			0.f, sd.settings.BlanketHeight <= 0.f ? 1.f : 0.f, v.fieldTileX * SnowDeformation::kTileSize, v.fieldTileY * SnowDeformation::kTileSize };
		surface.views[0] = a;
		surface.views[1] = b;
		surface.views[2] = topology;
		surface.land = land;
		surface.views[3] = blanket;
		surface.views[4] = fine;
		surface.sampler = sampler;
	}
	// Update the weather envelope even when ground drift is disabled.
	static void updateStorm(float dt)
	{
		auto* sky = globals::game::sky;
		if (!sky || !ready) {
			windIntensity = precipitation = blizzard = 0;
			return;
		}
		if (!(dt > 0))
			return;
		windIntensity = std::isfinite(sky->windSpeed) ? std::clamp(sky->windSpeed, 0.f, 1.f) : 0.f;
		const float blend = sky->lastWeather && std::isfinite(sky->currentWeatherPct) ? std::clamp(sky->currentWeatherPct, 0.f, 1.f) : 1.f;
		precipitation = snowing ? std::lerp(weatherDensity(sky->lastWeather), weatherDensity(sky->currentWeather), blend) : 0.f;
		const float target = severeSnow(precipitation, windIntensity);
		blizzard = stormEnvelope(blizzard, target, dt);
	}
	static BurstRequestGPU makePowderBurst()
	{
		BurstRequestGPU r{};
		r.forward = float3{ 1, 0, 0 };
		r.right = float3{ 0, 1, 0 };
		r.vertical = float3{ 0, 0, 1 };
		r.spawnPlacement = uint32_t(SpawnPlacement::kDirect);
		r.spawnShape = uint32_t(EmitterShape::kBox);
		r.seed = ++serial;
		r.priority = burstPriority;
		r.initialSpeed = { { 1, 1 }, uint32_t(DistributionType::kConstant), 1 };
		r.generalScalar = kSkyDriftScalar;
		return r;
	}

	static void advanceDrift(float dt, bool available)
	{
		auto& rt = ParticleRuntime::GetSingleton();
		auto* player = globals::game::player;
		auto* tes = globals::game::tes;
		auto* sky = globals::game::sky;
		groundReady = available && options.NeedsGround() && driftTemplate != kInvalidRoute && player && tes && sky &&
		              ScreenSpacePhysicalParticles::WindField::GetSingleton().Ready();
		if (!groundReady || !groundSnowNear || !options.groundDrift) {
			if (driftActive)
				(void)rt.RequestFeatureDrain(driftOwner);
			driftActive = false;
			credit = 0;
			return;
		}
		driftActive = true;
		if (!(dt > 0))
			return;
		const float storm = snowing ? windIntensity : 0.f;
		const auto centre = player->GetPosition();
		// Advect two crossing bands with weather wind. Local particle motion still uses the SSPP field.
		constexpr float ax = .014f, ay = .009f, bx = -.008f, by = .019f;
		constexpr float travelSpeed = 260.f, maxCredit = 9.f;
		constexpr float baseRate = 31.f, windRate = 35.f, stormRate = 48.f;
		constexpr float minRadius = 65.f, radialSpan = 540.f, maxRise = 360.f;
		constexpr unsigned radialBins = 43, goldenStep = 2654435769u;
		constexpr unsigned phaseBits = 24, phaseShift = std::numeric_limits<uint32_t>::digits - phaseBits;
		constexpr float phaseScale = ElevatedSnow::fullTurn / float(1u << phaseBits);
		constexpr float halfWidth = 54.f, minLift = 2.f, maxLift = 9.f;
		static_assert(minRadius + radialSpan + halfWidth < kReach);
		constexpr float calmGrains = 26.f, stormGrains = 6.f;
		constexpr float bandBase = .5f, bandPhaseAWeight = .27f, bandPhaseBWeight = .23f;
		static float phaseA = 0, phaseB = 0;
		const float angle = std::isfinite(sky->windAngle) ? sky->windAngle : 0.f;
		const float dx = std::cos(angle), dy = std::sin(angle);
		const float step = std::min(dt, ElevatedSnow::maxStepSeconds) * windIntensity * travelSpeed;
		phaseA = std::remainder(phaseA + step * (ax * dx + ay * dy), ElevatedSnow::fullTurn);
		phaseB = std::remainder(phaseB + step * (bx * dx + by * dy), ElevatedSnow::fullTurn);
		credit = std::min(maxCredit, credit + std::min(dt, ElevatedSnow::maxStepSeconds) * driftDensity * (baseRate + windRate * windIntensity + stormRate * storm));
		while (credit >= 1.f) {
			credit -= 1.f;
			const float theta = float((++sequence * goldenStep) >> phaseShift) * phaseScale;
			const float dist = minRadius + radialSpan * std::sqrt((float(sequence % radialBins) + .5f) / radialBins);
			const float x = centre.x + dist * std::cos(theta), y = centre.y + dist * std::sin(theta);
			float z = 0;
			if (!tes->GetLandHeight(RE::NiPoint3(x, y, centre.z), z) || !std::isfinite(z) || std::abs(z - centre.z) > maxRise) {
				continue;
			}
			auto r = makePowderBurst();
			r.ownerFeature = driftOwner;
			r.payloadID = kGroundPayload;
			r.particleTemplate = driftTemplate;
			r.count = uint32_t(std::round(calmGrains + stormGrains * blizzard));
			r.origin = float3{ x, y, z };
			r.spawnBoundsMin = float3{ x - halfWidth, y - halfWidth, z + minLift };
			r.spawnBoundsMax = float3{ x + halfWidth, y + halfWidth, z + maxLift };
			const float band = bandBase + bandPhaseAWeight * std::sin(ax * x + ay * y - phaseA) + bandPhaseBWeight * std::sin(bx * x + by * y - phaseB);
			r.shapeParameters.x = band;
			r.shapeParameters.w = clearanceUnits;
			r.shapeParameters.y = sensitivity;
			r.shapeParameters.z = storm;
			constexpr auto uniform = uint32_t(DistributionType::kUniform);
			r.lifetime = { { driftLifeMin * driftTime, (driftLifeMax - driftLifeStormCut * blizzard) * driftTime }, uniform, 1 };
			r.radius = { { driftRadiusMin * driftSize, driftRadiusMax * driftSize }, uniform, 1 };
			r.opacity = { { driftOpacityMin * driftOpacity, driftOpacityMax * driftOpacity }, uniform, 1 };
			(void)rt.QueueBurst(r);
		}
	}
	static void advanceLoft(float dt, bool exterior)
	{
		auto& rt = ParticleRuntime::GetSingleton();
		auto* player = globals::game::player;
		const bool ok = exterior && options.spindrift && Survey::hasSource() &&
		                player && Loft::kind != kInvalidRoute && surface.IsReady() && ScreenSpacePhysicalParticles::WindField::GetSingleton().Ready();
		if (!ok) {
			if (Loft::active) {
				Loft::reset();
				(void)rt.RequestFeatureDrain(Loft::feature);
			}
			Loft::active = false;
			return;
		}
		Loft::active = true;
		auto& bank = Loft::cache;
		if (!(dt > 0))
			return;
		auto* currentCell = player->GetParentCell();
		auto* currentWorld = currentCell ? currentCell->GetRuntimeData().worldSpace : nullptr;
		const uint32_t currentID = currentWorld ? currentWorld->GetFormID() : (currentCell ? currentCell->GetFormID() : 0u);
		static uint32_t lastID = 0;
		if (lastID != currentID) {
			const auto previous = lastID;
			lastID = currentID;
			if (previous) {
				Loft::reset();
				(void)rt.RequestFeatureDrain(Loft::feature);
				return;
			}
		}
		const auto pos = player->GetPosition();
		if (bank.locations.empty()) {
			Loft::flow = {};
			return;
		}
		if (clockTime - bank.last >= ElevatedSnow::Cache::lifetime || std::hypot(bank.px - pos.x, bank.py - pos.y) > ElevatedSnow::Cache::resetDistance) {
			Loft::reset();
			return;
		}
		auto& flow = Loft::flow;
		auto* sky = globals::game::sky;
		const float angle = sky && std::isfinite(sky->windAngle) ? sky->windAngle : 0.f;
		flow.advect(dt, angle, windIntensity);
		const float intensity = ElevatedSnow::rate(windIntensity, blizzard, Loft::gain);
		constexpr float sourceReach = 1550.f;
		constexpr float sourceSpanScale = .68f, sourceSpanMin = 5.f, sourceSpanMax = 16.f, sourceCrosswindScale = .72f;
		static_assert(sourceReach + sourceSpanMax < kReach);
		constexpr float lipLifetimeMin = 1.2f, roofLifetimeMin = .86f, lipLifetimeMax = 2.35f, roofLifetimeMax = 1.58f;
		constexpr float loftRadiusMin = 1.05f, loftRadiusMax = 1.95f;
		constexpr float loftOpacityMin = .58f, loftOpacityMax = .96f;
		for (unsigned channel = 0; channel < ElevatedSnow::deckCount; ++channel) {
			const bool lip = channel == ElevatedSnow::lipDeck;
			const auto& deck = bank.deck[channel];
			const unsigned n = unsigned(deck.size());
			auto& stream = flow.stream[channel];
			const float rate = ElevatedSnow::groupsPerSecond(lip, n, bank.stepUnits, intensity);
			const unsigned groups = stream.advance(dt, rate, n);
			for (unsigned group = 0; group < groups; ++group) {
				const auto& src = deck[stream.next()];
				const auto& q = src.sample;
				const float fade = ElevatedSnow::persistence(clockTime - src.seen);
				if (fade <= 0 || std::abs(q.x - pos.x) > sourceReach || std::abs(q.y - pos.y) > sourceReach)
					continue;
				const float power = fade * flow.gust(q.x, q.y);
				auto r = makePowderBurst();
				r.ownerFeature = Loft::feature;
				r.particleTemplate = Loft::kind;
				r.payloadID = lip ? kLipPayload : kRoofPayload;
				r.count = ElevatedSnow::grains(lip, blizzard);
				r.origin = float3{ q.x, q.y, q.z };
				// Local along-wind and crosswind offsets, rotated into the GPU wind field at birth.
				const float span = std::clamp(bank.stepUnits * sourceSpanScale, sourceSpanMin, sourceSpanMax);
				r.spawnBoundsMin = float3{ q.x - span, q.y - span * sourceCrosswindScale, q.z + kSourceLiftMin };
				r.spawnBoundsMax = float3{ q.x + span, q.y + span * sourceCrosswindScale, q.z + kSourceLiftMax };
				r.shapeParameters.x = blizzard;
				r.shapeParameters.y = sensitivity;
				r.shapeParameters.z = power;
				constexpr auto uniform = uint32_t(DistributionType::kUniform);
				r.lifetime = { { lip ? lipLifetimeMin : roofLifetimeMin, lip ? lipLifetimeMax : roofLifetimeMax }, uniform, 1 };
				r.radius = { { loftRadiusMin, loftRadiusMax }, uniform, 1 };
				r.opacity = { { loftOpacityMin, loftOpacityMax }, uniform, 1 };
				(void)rt.QueueBurst(r);
			}
		}
	}
	static bool surfaceCurrent(uint32_t frame)
	{
		return ready && renderFrame == frame && stampFrame == frame && surface.sampler;
	}
	bool needed()
	{
		if (!available() || !ScreenSpacePhysicalParticles::WindField::GetSingleton().settings.enabled)
			return false;
		const auto frame = globals::state->frameCountAtomic.load();
		return (options.NeedsGround() && groundSnowNear && driftTemplate != kInvalidRoute && surfaceCurrent(frame)) ||
		       (options.spindrift && Loft::kind != kInvalidRoute && ready && renderFrame == frame && Survey::hasSource());
	}
	void tick(float dt)
	{
		const auto frame = globals::state->frameCountAtomic.load();
		const bool valid = (options.NeedsGround() || options.spindrift) && surfaceCurrent(frame);
		if (valid)
			surface.SetupResources();
		const bool available = valid && surface.IsReady();
		surface.params.valid = uint32_t(available);
		updateStorm(dt);
		advanceDrift(dt, available);
		// The solver withdraws its banks itself, but only while the runtime draws.
		if (dt > 0 && !groundReady && !banksHeld())
			DriftField::solver.withdraw();
		advanceLoft(dt, ready && renderFrame == frame);
		surface.params.storm = uint32_t(std::round(std::clamp(blizzard, 0.f, 1.f) * kStormByteMax));
		if (dt > 0)
			clockTime += dt;
	}

	void configure(const Options& settings)
	{
		if (options.snowbanks != settings.snowbanks)
			DriftField::reset = true;
		options = settings;
	}
}
