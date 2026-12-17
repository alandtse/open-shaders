#include "Features/ElevatedSnowSources.h"
#include <bit>
#include "Features/ScreenSpacePhysicalParticles/Utils/SettingsUI.h"
#include "Features/SnowBankTransition.h"
#include "Features/SnowDeformation.h"
#include <fstream>
namespace SnowTransport
{
	using namespace ScreenSpacePhysicalParticles::Core;
	static constexpr float powderLight = 1.55f, windStretch = 1.95f, clearanceUnits = 3.f;
	static constexpr float driftSize = 1, driftOpacity = 1, driftTime = 1;
	static constexpr bool skyFlakes = true;
	static constexpr int wispPercent = 10;
	void renderParams(uint32_t* out, float a, float b)
	{
		// Keep the renderer layout shared with the original particle runtime.
		// Two 12-bit tuning values, two 10-bit sizes (1/50 unit), an 8-bit
		// percentage, an 11-bit drift scale and the flake mode flag.
		auto pack = [](float x, float scale, float limit) {
			return uint32_t(std::clamp(x * scale, 0.f, limit) + .5f);
		};
		out[0] = pack(powderLight, 1000, 4095) | (pack(std::min(a, b), 50, 1023) << 12) | (pack(std::max(a, b), 50, 1023) << 22);
		out[1] = pack(windStretch, 1000, 4095) | (uint32_t(std::clamp(wispPercent, 0, 30)) << 12) |
		         (pack(driftSize, 1000, 2047) << 20) | (skyFlakes ? 0x80000000u : 0u);
	}
	bool available()
	{
		return globals::features::physicalSnow.loaded && globals::features::snowDeformation.loaded;
	}

	static Options options;
	static bool ready = false, groundReady = false;
	static bool solidBound = false, waterBound = false;
	static bool snowing = false, driftActive = false;
	static constexpr float driftDensity = 1, sensitivity = 1;
	static float credit = 0, windIntensity = 0;
	static uint32_t driftOwner = kInvalidRoute, driftTemplate = kInvalidRoute, sequence = 0, patches = 0, misses = 0, rejected = 0;
	static constexpr int driftBudget = 4096;
	void setSnowing(bool value) { snowing = value; }
	static float clockTime = 0, nextReport = 0;
	static uint32_t worldID = 0, stampFrame = ~0u, renderFrame = ~0u, serial = 0;
	static void report(const std::string& line)
	{
		if (auto dir = logger::log_directory()) {
			std::ofstream out(*dir / "SnowTransport.log", std::ios::app);
			out << std::time(nullptr) << " " << line << '\n';
		}
	}
	namespace LocalWind
	{
		static constexpr float shelter = 1.f, boost = 1.f, wake = 1.f;
		static int display = 0;
		static std::array<float, 4> params()
		{
			return { shelter, boost, wake, clockTime };
		}
	}
	namespace Loft
	{
		static ElevatedSnow::Cache cache;
		static bool colour = false;
		static constexpr float gain = 1;
		static ElevatedSnow::Flow flow;
		static constexpr int budget = 2048;
		static uint32_t feature = kInvalidRoute, kind = kInvalidRoute, queued[2]{}, failed = 0;
		static bool active = false;
		static void reset()
		{
			cache.clear();
			flow = {};
		}
	}

	inline float severeSnow(float precipitation, float wind)
	{
		auto curve = [](float a) {float v=std::clamp(a,0.f,1.f);return v*v*(3.f-2.f*v); };
		return curve((precipitation - 2.5f) / 3.5f) * curve((wind - .48f) / .4f);
	}
	inline float stormEnvelope(float current, float target, float dt)
	{
		const float tau = target > current ? .55f : 4.f;
		return std::lerp(current, target, 1.f - std::exp(-std::clamp(dt, 0.f, .1f) / tau));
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
		float raw = rain->GetSettingValue(Data::DataID::kParticleDensity).f;
		return std::isfinite(raw) ? std::clamp(raw, 0.f, 12.f) : 0.f;
	}
	static uint32_t telemetry[kTraceWords]{}, drawCalls = 0;
	static constexpr uint32_t tag = 0x53540300u;
	void receive(const uint32_t* data) { std::copy_n(data, kTraceWords, telemetry); }
	void drew() { ++drawCalls; }
	static void logTrace()
	{
		for (unsigned i : { 2u, 4u, 5u }) {
			const auto* v = telemetry + 16 * i;
			report(std::format("GPU {} total born={} {}={} {}={} windReject={} routed={} dynamic={} simSteps={} visibleSteps={} expired={} hits={} recycled={} routeFail={} visibleBirth={} {}={} invalid={} oldAge={}",
				i == 2 ? "drift" : i == 4 ? "loft" :
											"edge",
				v[0], i >= 4 ? "noDownwindDrop" : "snowReject", v[1], i >= 4 ? "geometryReject" : "groundReject", v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], i == 4 ? "carriedOverDrop" : "inactive", v[13], v[14], v[15]));
		}
		report(std::format("wind shelter={:.2f} boost={:.2f} eddies={:.2f} overlay={}",
			LocalWind::shelter, LocalWind::boost, LocalWind::wake, LocalWind::display));
		for (unsigned i = 0; i < 2; ++i) {
			const auto* w = telemetry + 96 + 8 * i;
			report(std::format("wind {} total shelterReject={} open={} lee={} covered={} ridge={} corner={} wake={} calm={}",
				i ? "elevated" : "ground", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]));
		}
		report(std::format("snowDrawCalls={}", drawCalls));
		drawCalls = 0;
	}
	struct Surface
	{
		struct alignas(16) Params
		{
			float x, y;
			int bx, by;
			uint32_t flags, blanket, fine, valid;
			float cx, cy, scale, bias;
			float lift, flat, originX, originY;
			std::array<float, 4> wind{};
		} params{};
		winrt::com_ptr<ID3D11Buffer> cb;
		ID3D11ShaderResourceView* views[5]{};
		ID3D11SamplerState* sampler{};
		bool IsReady() const { return cb != nullptr; }
		void SetupResources()
		{
			if (cb || !globals::d3d::device)
				return;
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = sizeof(Params);
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, cb.put())))
				report("ERROR surface buffer");
		}
	};
	static Surface surface;
#include "Features/SnowRedistribution.inl"
#include "Features/ElevatedSurvey.inl"
	static_assert(sizeof(Surface::Params) == 80);
	void bindWind(ID3D11DeviceContext* dc)
	{
		if (!surface.cb) {
			ID3D11Buffer* empty = nullptr;
			dc->CSSetConstantBuffers(4, 1, &empty);
			return;
		}
		surface.params.wind = LocalWind::params();
		auto* buffer = surface.cb.get();
		dc->UpdateSubresource(buffer, 0, nullptr, &surface.params, 0, 0);
		dc->CSSetConstantBuffers(4, 1, &buffer);
	}
	void bind(ID3D11DeviceContext* dc, bool solid, bool water)
	{
		solidBound = solid;
		waterBound = water;
		bindWind(dc);
		if (!surface.cb)
			return;
		if (surface.params.valid && stampFrame == globals::state->frameCountAtomic.load()) {
			dc->CSSetShaderResources(9, 5, surface.views);
			dc->CSSetSamplers(2, 1, &surface.sampler);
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
		report("Snow accumulation session");
		if (renderClass == kInvalidRoute)
			return;
		surface.SetupResources();
		SimulationProfileGPU sim{};
		sim.aerodynamicDragCoefficient = .6f;
		sim.massPerArea = .28f;
		sim.materialDensity = 120.f;
		sim.aerodynamicVariation = .35f;
		sim.surfaceOffset = .1f;
		sim.collisionMask = uint32_t(CollisionChannel::kWorldSolid) | uint32_t(CollisionChannel::kWater);
		sim.queryPolicy = uint32_t(CollisionQueryPolicy::kSolidHeightField) | uint32_t(CollisionQueryPolicy::kWaterHeightField) | uint32_t(CollisionQueryPolicy::kRadialDepth);
		sim.simulationClass = uint32_t(SimulationClass::kWorldWater);
		CollisionRuleGPU rule{};
		rule.response = uint32_t(CollisionResponse::kKill);
		rule.collisionRadiusScale = .05f;
		ParticleTemplateGPU pt{};
		pt.renderClass = renderClass;
		pt.lifecyclePhase = uint32_t(LifecyclePhase::kDynamic);
		pt.spawnPlacement = uint32_t(SpawnPlacement::kDirect);
		driftOwner = rt.RegisterFeature("SnowTransport.Drift");
		if (driftOwner == kInvalidRoute || !rt.SetFeatureLiveParticleBudget(driftOwner, uint32_t(driftBudget)))
			return;
		sim.acceleration = float3{ 0, 0, 0 };
		sim.fallSpeed = 16.f;
		sim.windInfluence = .76f;
		sim.flutterStrength = .13f;
		sim.flutterFrequency = 1.2f;
		auto driftProfile = rt.RegisterSimulationProfile("SnowTransport.Drift", sim);
		if (driftProfile == kInvalidRoute)
			return;
		rt.SetCollisionRule(driftProfile, CollisionChannel::kWorldSolid, rule);
		rt.SetCollisionRule(driftProfile, CollisionChannel::kWater, rule);
		pt.simulationProfile = driftProfile;
		driftTemplate = rt.RegisterParticleTemplate("SnowTransport.Drift", pt);
		report(std::format("drift owner={} template={} budget={}", driftOwner, driftTemplate, driftBudget));
		Loft::feature = rt.RegisterFeature("SnowTransport.Elevated");
		if (Loft::feature == kInvalidRoute || !rt.SetFeatureLiveParticleBudget(Loft::feature, uint32_t(Loft::budget))) {
			report("ERROR elevated feature registration");
			return;
		}
		// Quadratic aerodynamic drag plus gravity, with the uncapped overhead field as an extra collider.
		sim.fallSpeed = 0;
		sim.acceleration = float3{ 0, 0, -260.f };
		sim.aerodynamicDragCoefficient = .92f;
		sim.massPerArea = .19f;
		sim.aerodynamicVariation = .24f;
		sim.flutterStrength = .12f;
		sim.queryPolicy |= uint32_t(CollisionQueryPolicy::kOverheadHeightField);
		auto elevatedProfile = rt.RegisterSimulationProfile("SnowTransport.Elevated", sim);
		if (elevatedProfile == kInvalidRoute) {
			report("ERROR elevated profile registration");
			return;
		}
		rt.SetCollisionRule(elevatedProfile, CollisionChannel::kWorldSolid, rule);
		rt.SetCollisionRule(elevatedProfile, CollisionChannel::kWater, rule);
		pt.simulationProfile = elevatedProfile;
		Loft::kind = rt.RegisterParticleTemplate("SnowTransport.Elevated", pt);
		report(std::format("elevated owner={} profile={} template={} budget={}", Loft::feature, elevatedProfile, Loft::kind, Loft::budget));
	}
	void resetElevated() { Loft::reset(); }
	void renderer(bool value)
	{
		ready = value;
		renderFrame = globals::state->frameCountAtomic.load();
	}
	void begin(uint32_t world, float x, float y, int bx, int by, ID3D11ShaderResourceView* blanket, ID3D11ShaderResourceView* fine, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, ID3D11ShaderResourceView* topology, ID3D11SamplerState* sampler)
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
		const auto& sd = globals::features::snowDeformation;
		const auto v = sd.GetSurfaceView();
		surface.params = { x, y, bx, by, 0, uint32_t(blanket != nullptr), uint32_t(fine != nullptr), 0,
			v.blanketCentreX, v.blanketCentreY, v.blanketFadeScale, v.blanketFadeBias,
			0.f, sd.settings.BlanketHeight <= 0.f ? 1.f : 0.f, v.fieldTileX * 48.f, v.fieldTileY * 48.f };
		surface.views[0] = a;
		surface.views[1] = b;
		surface.views[2] = topology;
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
	static void advanceDrift(float dt, bool available)
	{
		auto& rt = ParticleRuntime::GetSingleton();
		auto* player = globals::game::player;
		auto* tes = globals::game::tes;
		auto* sky = globals::game::sky;
		groundReady = available && options.NeedsGround() && driftTemplate != kInvalidRoute && player && tes && sky &&
		              ScreenSpacePhysicalParticles::WindField::GetSingleton().Ready();
		if (!groundReady || !options.groundDrift) {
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
		static float phaseA = 0, phaseB = 0;
		const float angle = std::isfinite(sky->windAngle) ? sky->windAngle : 0.f;
		const float dx = std::cos(angle), dy = std::sin(angle);
		const float step = std::min(dt, .1f) * windIntensity * 260.f;
		phaseA = std::remainder(phaseA + step * (.014f * dx + .009f * dy), 6.2831853f);
		phaseB = std::remainder(phaseB + step * (-.008f * dx + .019f * dy), 6.2831853f);
		credit = std::min(9.f, credit + std::min(dt, .1f) * driftDensity * (31.f + 35.f * windIntensity + 48.f * storm));
		while (credit >= 1.f) {
			credit -= 1.f;
			const float theta = float((++sequence * 2654435769u) >> 8) * (6.2831853f / 16777216.f);
			const float dist = 65.f + 540.f * std::sqrt((float(sequence % 43u) + .5f) / 43.f);
			const float x = centre.x + dist * std::cos(theta), y = centre.y + dist * std::sin(theta);
			float z = 0;
			if (!tes->GetLandHeight(RE::NiPoint3(x, y, centre.z), z) || !std::isfinite(z) || std::abs(z - centre.z) > 360.f) {
				++misses;
				continue;
			}
			BurstRequestGPU r{};
			r.ownerFeature = driftOwner;
			r.payloadID = tag + 2;
			r.particleTemplate = driftTemplate;
			r.seed = ++serial;
			r.priority = 1;
			r.count = uint32_t(std::round(26.f + 6.f * blizzard));
			r.origin = float3{ x, y, z };
			r.forward = float3{ 1, 0, 0 };
			r.right = float3{ 0, 1, 0 };
			r.vertical = float3{ 0, 0, 1 };
			r.spawnPlacement = uint32_t(SpawnPlacement::kDirect);
			r.spawnShape = uint32_t(EmitterShape::kBox);
			r.spawnBoundsMin = float3{ x - 54, y - 54, z + 2 };
			r.spawnBoundsMax = float3{ x + 54, y + 54, z + 9 };
			const float band = .5f + .27f * std::sin(.014f * x + .009f * y - phaseA) + .23f * std::sin(-.008f * x + .019f * y - phaseB);
			r.shapeParameters.x = band;
			r.generalScalar = -2.f;
			r.shapeParameters.w = clearanceUnits;
			r.shapeParameters.y = sensitivity;
			r.shapeParameters.z = storm;
			constexpr auto uniform = uint32_t(DistributionType::kUniform);
			r.initialSpeed = { { 1, 1 }, uint32_t(DistributionType::kConstant), 1 };
			r.lifetime = { { .74f * driftTime, (1.32f - .14f * blizzard) * driftTime }, uniform, 1 };
			r.radius = { { .68f * driftSize, 1.37f * driftSize }, uniform, 1 };
			r.opacity = { { .5f * driftOpacity, .86f * driftOpacity }, uniform, 1 };
			if (rt.QueueBurst(r))
				++patches;
			else
				++rejected;
		}
	}
	static void advanceLoft(float dt, bool exterior)
	{
		auto& rt = ParticleRuntime::GetSingleton();
		auto* player = globals::game::player;
		const bool ok = exterior && options.spindrift && !globals::game::isVR &&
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
		if (clockTime - bank.last >= ElevatedSnow::Cache::lifetime || std::hypot(bank.px - pos.x, bank.py - pos.y) > 900.f) {
			Loft::reset();
			return;
		}
		auto& flow = Loft::flow;
		auto* sky = globals::game::sky;
		const float angle = sky && std::isfinite(sky->windAngle) ? sky->windAngle : 0.f;
		flow.advect(dt, angle, windIntensity);
		const float intensity = ElevatedSnow::rate(windIntensity, blizzard, Loft::gain);
		for (unsigned channel = 0; channel < 2; ++channel) {
			const bool lip = channel == 1;
			const auto& deck = bank.deck[channel];
			const unsigned n = unsigned(deck.size());
			auto& stream = flow.stream[channel];
			flow.rates[channel] = ElevatedSnow::groupsPerSecond(lip, n, bank.stepUnits, intensity);
			const unsigned groups = stream.advance(dt, flow.rates[channel], n);
			for (unsigned group = 0; group < groups; ++group) {
				const auto& src = deck[stream.next()];
				const auto& q = src.sample;
				const float fade = ElevatedSnow::persistence(clockTime - src.seen);
				if (fade <= 0 || std::abs(q.x - pos.x) > 1550 || std::abs(q.y - pos.y) > 1550)
					continue;
				const float power = fade * flow.gust(q.x, q.y);
				BurstRequestGPU r{};
				r.ownerFeature = Loft::feature;
				r.particleTemplate = Loft::kind;
				r.payloadID = tag + (lip ? 5u : 4u);
				r.seed = ++serial;
				r.priority = 1;
				r.count = ElevatedSnow::grains(lip, blizzard);
				r.origin = float3{ q.x, q.y, q.z };
				r.forward = float3{ 1, 0, 0 };
				r.right = float3{ 0, 1, 0 };
				r.vertical = float3{ 0, 0, 1 };
				r.spawnPlacement = uint32_t(SpawnPlacement::kDirect);
				r.spawnShape = uint32_t(EmitterShape::kBox);
				// Local along-wind and crosswind offsets, rotated into the GPU wind field at birth.
				const float span = std::clamp(bank.stepUnits * .68f, 5.f, 16.f);
				r.spawnBoundsMin = float3{ q.x - span, q.y - span * .72f, q.z + 3 };
				r.spawnBoundsMax = float3{ q.x + span, q.y + span * .72f, q.z + 9 };
				r.generalScalar = -2.f;
				r.shapeParameters.x = blizzard;
				r.shapeParameters.y = sensitivity;
				r.shapeParameters.z = power;
				r.shapeParameters.w = Loft::colour ? 1.f : 0.f;
				constexpr auto uniform = uint32_t(DistributionType::kUniform);
				r.initialSpeed = { { 1, 1 }, uint32_t(DistributionType::kConstant), 1 };
				r.lifetime = { { lip ? 1.2f : .86f, lip ? 2.35f : 1.58f }, uniform, 1 };
				r.radius = { { 1.05f, 1.95f }, uniform, 1 };
				r.opacity = { { .58f, .96f }, uniform, 1 };
				if (rt.QueueBurst(r))
					++Loft::queued[lip];
				else
					++Loft::failed;
			}
		}
	}
	void tick(float dt)
	{
		auto& rt = ParticleRuntime::GetSingleton();
		const auto frame = globals::state->frameCountAtomic.load();
		const bool valid = (options.NeedsGround() || options.spindrift) && ready && renderFrame == frame && stampFrame == frame && surface.sampler;
		if (valid)
			surface.SetupResources();
		const bool available = valid && surface.IsReady();
		surface.params.valid = uint32_t(available);
		surface.params.flags = 16u;  // Depth-dependent loose snow supply.
		updateStorm(dt);
		advanceDrift(dt, available);
		advanceLoft(dt, ready && renderFrame == frame);
		surface.params.flags |= uint32_t(std::round(std::clamp(blizzard, 0.f, 1.f) * 255.f)) << 8;
		if (dt > 0)
			clockTime += dt;
		if (clockTime >= nextReport && driftOwner != kInvalidRoute && ScreenSpacePhysicalParticles::SettingsUI::DeveloperMode()) {
			nextReport = clockTime + 2;
			logTrace();
			surveyHealth();
			report(std::format("redistribute enabled={} frozen={} rate={:.2f} bank={:.1f} erosion={:.2f} capture={:.2f} repose={:.2f} display={} status={}",
				options.snowbanks, DriftField::freeze, DriftField::rate, DriftField::bank, DriftField::erosion, DriftField::capture, DriftField::repose, DriftField::display, DriftField::status));
			for (auto& f : rt.FeatureInfos())
				if (f.id == Loft::feature)
					report(std::format("elevated active={} colour={} surfaces={} edges={} retained={} isolated={} surfaceBursts={} edgeBursts={} queueFailures={} requested={} granted={} live={} dropped={} clamped={} limit={}",
						Loft::active, Loft::colour, Loft::cache.deck[0].size(), Loft::cache.deck[1].size(), Loft::cache.retained, Loft::cache.isolated,
						Loft::queued[0], Loft::queued[1], Loft::failed, f.requestedParticles, f.grantedParticles, f.liveParticles, f.droppedParticles, f.budgetClampedParticles, Loft::budget));
			report(std::format("flow surfaceGroupsPerSec={:.1f} edgeGroupsPerSec={:.1f} grainsPerSurface={} grainsPerEdge={} carriedOverDrop={}",
				Loft::flow.rates[0], Loft::flow.rates[1], ElevatedSnow::grains(false, blizzard), ElevatedSnow::grains(true, blizzard), telemetry[4 * 16 + 13]));
			Loft::queued[0] = Loft::queued[1] = Loft::failed = 0;
			for (auto& f : rt.FeatureInfos())
				if (f.id == driftOwner)
					report(std::format("drift={} solidBound={} waterBound={} windReady={} wind={:.3f} snowing={} density={:.2f} sensitivity={:.2f} patches={} terrainMiss={} failures={} requested={} granted={} live={} dropped={} clamped={} limit={}", driftActive, solidBound, waterBound, ScreenSpacePhysicalParticles::WindField::GetSingleton().Ready(), windIntensity, snowing, driftDensity, sensitivity, patches, misses, rejected, f.requestedParticles, f.grantedParticles, f.liveParticles, f.droppedParticles, f.budgetClampedParticles, driftBudget));
			solidBound = waterBound = false;
			patches = misses = rejected = 0;
		}
	}
	void configure(const Options& settings)
	{
		if (options.snowbanks != settings.snowbanks)
			DriftField::reset = true;
		options = settings;
		if (!ScreenSpacePhysicalParticles::SettingsUI::DeveloperMode()) {
			DriftField::display = LocalWind::display = Survey::display = 0;
			DriftField::freeze = false;
			DriftField::rate = 1.f;
			Survey::recording = Survey::force = Loft::colour = false;
		}
	}
	void drawDiagnostics()
	{
		DriftField::menu();
		ImGui::Combo("Wind markers", &LocalWind::display, "Off\0Exposed surfaces and roofs\0Ground and under cover\0");
		ImGui::Checkbox("Colour elevated particles by source", &Loft::colour);
		surveyMenu();
		if (ImGui::Button("Log next frame"))
			nextReport = 0;
	}
}
