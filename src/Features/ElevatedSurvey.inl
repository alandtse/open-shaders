// Included in SnowTransport. The post-world pass owns the bindings until SSPP restores the context.
namespace Survey
{
	using namespace ElevatedSnow;
	static int display = 0, spacing = 5;
	static float rise = 48, normal = .48f, albedo = .35f, climate = .22f, size = 4;
	static bool recording = false, force = false;
	static const char* status = "Waiting for a world frame";
	static unsigned frames = 0;
	static Sample aim{};
	static constexpr const char* names[]{ "Outside", "Missing", "No land", "Low", "Water", "Off screen", "Depth mismatch",
		"Steep", "Uncertain", "Dark or tinted", "Likely snow", "Likely snowy edge" };
	static std::array<unsigned, 12> stats{};
	struct Resources
	{
		winrt::com_ptr<ID3D11ComputeShader> cs;
		winrt::com_ptr<ID3D11VertexShader> vs;
		winrt::com_ptr<ID3D11PixelShader> ps;
		winrt::com_ptr<ID3D11Buffer> cb, samples, staging;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11SamplerState> sampler;
		bool failed = false, pending = false;
		float next = 0, nextScan = 0, capturedAt = 0, capturedStep = 0;
		unsigned capturedRevision = 0;
		int capturedStride = 0;
		float capturedX = 0, capturedY = 0;
		bool feed = false, writeLog = false;
		std::vector<Sample> snapshot;
		std::string capture;
		bool init()
		{
			if (failed)
				return false;
			if (sampler)
				return true;
			auto* dev = globals::d3d::device;
			if (!dev)
				return false;
			failed = true;
			const auto path = L"Data\\Shaders\\PhysicalSnow\\ElevatedSurvey.hlsl";
			cs.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(path, { { "SURVEY_CS", "1" } }, "cs_5_0", "SurveyCS")));
			vs.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(path, { { "SURVEY_VS", "1" } }, "vs_5_0", "SurveyVS")));
			ps.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(path, { { "SURVEY_PS", "1" } }, "ps_5_0", "SurveyPS")));
			if (!cs || !vs || !ps) {
				report("survey ERROR shader compilation");
				return false;
			}
			D3D11_BUFFER_DESC b{};
			b.ByteWidth = sizeof(Params);
			b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (FAILED(dev->CreateBuffer(&b, nullptr, cb.put())))
				return false;
			b.ByteWidth = sizeof(Sample) * count;
			b.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			b.StructureByteStride = sizeof(Sample);
			if (FAILED(dev->CreateBuffer(&b, nullptr, samples.put())))
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
			sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sv.Buffer.NumElements = count;
			D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
			uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uv.Buffer.NumElements = count;
			if (FAILED(dev->CreateShaderResourceView(samples.get(), &sv, srv.put())) ||
				FAILED(dev->CreateUnorderedAccessView(samples.get(), &uv, uav.put())))
				return false;
			b = {};
			b.ByteWidth = sizeof(Sample) * count;
			b.Usage = D3D11_USAGE_STAGING;
			b.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (FAILED(dev->CreateBuffer(&b, nullptr, staging.put())))
				return false;
			D3D11_SAMPLER_DESC sd{};
			sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			sd.MaxAnisotropy = 1;
			sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
			if (FAILED(dev->CreateSamplerState(&sd, sampler.put())))
				return false;
			failed = false;
			report("survey ready samples=16384 mode=overhead-minus-land elevatedEmission=available");
			return true;
		}
		void poll(ID3D11DeviceContext* dc)
		{
			if (!pending)
				return;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			auto hr = dc->Map(staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
				return;
			pending = false;
			if (FAILED(hr)) {
				report(std::format("survey readback failure {:#x}", uint32_t(hr)));
				return;
			}
			auto data = static_cast<const Sample*>(mapped.pData);
			feed = feed && Loft::active && capturedRevision == Loft::cache.revision && clockTime - capturedAt < .6f;
			if (feed || writeLog)
				std::copy_n(data, count, snapshot.data());
			dc->Unmap(staging.get(), 0);
			if (feed)
				Loft::cache.refresh(snapshot.data(), capturedAt, capturedStep, capturedStride, capturedX, capturedY);
			if (!writeLog)
				return;
			data = snapshot.data();
			std::array<unsigned, 12> counts{};
			std::array<Sample, 12> examples{};
			std::array<unsigned, 5> histogram{};
			unsigned invalid = 0;
			std::array<unsigned, 8> zones{};
			float raw = 0, adjusted = 0;
			unsigned points = 0;
			aim = {};
			for (unsigned i = 0; i < count; i++) {
				const auto& r = data[i];
				if (r.zone && r.zone < zones.size()) {
					++zones[r.zone];
					++points;
					raw += r.rawSpeed;
					adjusted += r.localSpeed;
				}
				if (r.kind >= counts.size()) {
					++invalid;
					continue;
				}
				if (r.kind >= 7 && r.centrePixels <= 90.f && (!aim.kind || r.centrePixels < aim.centrePixels))
					aim = r;
				if (counts[r.kind]++ == 0 || r.rise > examples[r.kind].rise)
					examples[r.kind] = r;
				if (r.kind >= 8 && r.lightness >= 0 && r.lightness <= 1)
					++histogram[std::min(4u, unsigned(r.lightness * 5))];
			}
			stats = counts;
			report(std::format("wind map samples={} open={} lee={} covered={} ridge={} corner={} wake={} calm={} meanRaw={:.1f} meanAdjusted={:.1f}",
				points, zones[1], zones[2], zones[3], zones[4], zones[5], zones[6], zones[7], raw / std::max(1u, points), adjusted / std::max(1u, points)));
			report(std::format("survey {} outside={} missing={} noLand={} low={} water={} offscreen={} depthMismatch={} slope={} uncertain={} darkOrTinted={} likely={} edge={} invalid={} lumaBins={},{},{},{},{}",
				capture, counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], counts[6], counts[7], counts[8], counts[9], counts[10], counts[11], invalid,
				histogram[0], histogram[1], histogram[2], histogram[3], histogram[4]));
			if (aim.kind)
				report(std::format("survey aim kind={} distancePx={:.1f} xyz={:.1f},{:.1f},{:.1f} rise={:.1f} nz={:.2f} climate={:.3f} albedoY={:.3f}",
					aim.kind, aim.centrePixels, aim.x, aim.y, aim.z, aim.rise, aim.nz, aim.cover, aim.lightness));
			for (unsigned k = 7; k < 12; ++k)
				if (counts[k]) {
					const auto& s = examples[k];
					report(std::format("survey highest kind={} xyz={:.1f},{:.1f},{:.1f} rise={:.1f} nz={:.2f} climate={:.3f} albedoY={:.3f}",
						k, s.x, s.y, s.z, s.rise, s.nz, s.cover, s.lightness));
				}
		}
	};
	static Resources gpu;
	static void run(ID3D11DeviceContext* dc, ID3D11Buffer* camera, float width, float height)
	{
		++frames;
		auto* change = redistributionView(worldID);
		const int overlay = DriftField::display ? (change ? 5 + DriftField::display : 0) : LocalWind::display ? LocalWind::display + 3 :
		                                                                                                        display;
		gpu.poll(dc);
		if (!Loft::active && !recording && !overlay && !force) {
			status = "Off";
			return;
		}
		if (globals::game::isVR) {
			status = "Survey supports flat screen only";
			return;
		}
		if (!ready || renderFrame != globals::state->frameCountAtomic.load() || !globals::game::player) {
			status = "Waiting for exterior";
			return;
		}
		auto& h = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
		if (!camera || !h.Ready() || !h.OcclusionSRV() || !h.TerrainSurveySRV() || width < 4 || height < 4) {
			status = "Waiting for height capture";
			return;
		}
		if (!gpu.init()) {
			status = "Survey setup failed - see log";
			return;
		}
		const bool logDue = force || (recording && clockTime >= gpu.next);
		const bool scanDue = Loft::active && clockTime >= gpu.nextScan;
		const bool copy = !gpu.pending && (logDue || scanDue);
		if (!overlay && !copy)
			return;
		auto& sc = globals::features::snowCover;
		const auto frame = sc.GetCommonBufferData(true);
		const auto& world = frame.wsettings;
		Params p{};
		p.cx = h.Center().x;
		p.cy = h.Center().y;
		p.halfWidth = h.HalfExtent();
		p.texel = h.TexelSize();
		p.wx = h.WaterCenter().x;
		p.wy = h.WaterCenter().y;
		p.waterHalf = h.WaterHalfExtent();
		p.waterReady = h.WaterReady() && h.WaterSRV() && p.waterHalf > 0 ? 1.f : 0.f;
		p.width = width;
		p.height = height;
		p.minRise = rise;
		p.minNormal = normal;
		p.stride = float(spacing);
		p.albedoGate = albedo;
		p.snowGate = climate;
		p.size = size;
		p.display = float(overlay);
		p.pad = logDue ? 1.f : 0.f;
		if (overlay == 13)
			p.pad = (logDue ? 1.f : -1.f) * std::max(.001f, std::min(DriftField::bank, 64.f - static_cast<float>(globals::features::snowDeformation.settings.BlanketHeight)));
		auto wind = LocalWind::params();
		std::copy(wind.begin(), wind.end(), p.wind);
		ID3D11ShaderResourceView* map = nullptr;
		if (sc.loaded && world.EnableSnowCover && sc.views[6]) {
			map = sc.views[6].get();
			p.climateReady = 1;
			p.scaleX = world.mapScale.x;
			p.scaleY = world.mapScale.y;
			p.offsetX = world.mapOffset.x;
			p.offsetY = world.mapOffset.y;
			p.range = world.mapZscale;
			p.bias = frame.SeasonalAltitude - frame.settings.SnowHeightOffset;
			p.blend = world.BlendSmoothness;
			p.accumulation = frame.TimeSnowing * frame.TimeSnowing * frame.TimeSnowing * std::max(500.f, frame.SnowingDensity) / 500.f;
			p.minAngle = world.MinAngle;
			p.maxAngle = world.MaxAngle;
			p.fadeStart = world.WeatherFadeStart;
			p.fadeEnd = world.WeatherFadeEnd;
			p.fires = std::min(8u, frame.fireMelt.Count);
			p.strength = frame.fireMelt.Strength;
			p.fireScale = frame.fireMelt.RadiusScale;
			static_assert(sizeof(p.spheres) == sizeof(frame.fireMelt.Spheres));
			std::memcpy(p.spheres, frame.fireMelt.Spheres, sizeof(p.spheres));
		}
		auto* depth = globals::deferred->sceneDepthFinal ? Util::GetCurrentSceneDepthSRV() : nullptr;
		auto* colour = depth ? Util::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[ALBEDO].SRV) : nullptr;
		p.depthReady = depth ? 1.f : 0.f;
		p.albedoReady = colour ? 1.f : 0.f;
		status = !depth ? "No final depth - geometry only" : !colour ? "No albedo - geometry only" :
		                                                 !map        ? "No Snow Cover map - low confidence" :
		                                                               "Survey active";
		// Redistribution markers read the existing solver state directly in the vertex shader.
		// Only run the full survey for elevated acquisition, telemetry or another marker view.
		const bool surveyPass = copy || overlay < 6;
		if (surveyPass)
			ScreenSpacePhysicalParticles::WindField::GetSingleton().BindSimulation(dc);
		ID3D11ShaderResourceView* views[]{ h.OcclusionSRV(), h.TerrainSurveySRV(), p.waterReady ? h.WaterSRV() : nullptr, map, depth, colour, h.SRV() };
		auto* cb = gpu.cb.get();
		auto* sampler = gpu.sampler.get();
		auto* output = gpu.uav.get();
		dc->UpdateSubresource(cb, 0, nullptr, &p, 0, 0);
		ID3D11ShaderResourceView* empty[7]{};
		if (surveyPass) {
			dc->CSSetConstantBuffers(0, 1, &cb);
			dc->CSSetConstantBuffers(12, 1, &camera);
			dc->CSSetSamplers(0, 1, &sampler);
			dc->CSSetShaderResources(0, 7, views);
			dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			dc->CSSetShader(gpu.cs.get(), nullptr, 0);
			dc->Dispatch(16, 16, 1);
			output = nullptr;
			dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			dc->CSSetShaderResources(0, 7, empty);
			dc->CSSetShaderResources(25, 4, empty);
			dc->CSSetShader(nullptr, nullptr, 0);
		}
		if (copy) {
			const auto pos = globals::game::player->GetPosition();
			gpu.snapshot.resize(count);
			gpu.feed = Loft::active && depth && colour && map;
			gpu.capturedX = pos.x;
			gpu.capturedY = pos.y;
			gpu.capturedAt = clockTime;
			gpu.capturedStep = p.texel * p.stride;
			gpu.capturedStride = spacing;
			gpu.capturedRevision = Loft::cache.revision;
			gpu.writeLog = logDue;
			if (logDue)
				gpu.capture = std::format("capture={} world={:08X} player={:.0f},{:.0f},{:.0f} centre={:.0f},{:.0f} cap={:.0f} top={:.0f} step={:.0f} depth={} albedo={} map={} waterReady={} rise={} nz={} minY={} minCover={} display={}",
					std::time(nullptr), worldID, pos.x, pos.y, pos.z, p.cx, p.cy, h.TopZ(), h.OcclusionTopZ(), p.texel * p.stride,
					p.depthReady, p.albedoReady, p.climateReady, p.waterReady, rise, normal, albedo, climate, overlay);
			dc->CopyResource(gpu.staging.get(), gpu.samples.get());
			if (logDue)
				gpu.next = clockTime + 2.f;
			gpu.nextScan = clockTime + .25f;
			gpu.pending = true;
			force = false;
		}
		if (overlay) {
			auto* points = gpu.srv.get();
			dc->VSSetShaderResources(1, 1, &change);
			dc->VSSetShaderResources(0, 1, &points);
			dc->VSSetConstantBuffers(0, 1, &cb);
			dc->VSSetConstantBuffers(12, 1, &camera);
			dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			dc->VSSetShader(gpu.vs.get(), nullptr, 0);
			dc->PSSetShader(gpu.ps.get(), nullptr, 0);
			dc->Draw(6 * (overlay >= 6 ? DriftField::nodes : count), 0);
			dc->VSSetShaderResources(0, 2, empty);
		}
	}
}
void surveyDraw(ID3D11DeviceContext* dc, ID3D11Buffer* camera, float width, float height)
{
	try {
		DriftField::solver.run(dc);
	} catch (const std::exception& e) {
		DriftField::solver.failed = true;
		report(std::format("redistribute ERROR {}", e.what()));
	}
	try {
		Survey::run(dc, camera, width, height);
	} catch (const std::exception& e) {
		Survey::gpu.failed = true;
		report(std::format("survey ERROR {}", e.what()));
	}
}
void surveyClear()
{
	DriftField::solver = {};
	Loft::reset();
	Survey::gpu = {};
	Survey::stats = {};
	Survey::aim = {};
	Survey::status = "Waiting for shaders";
}
static void surveyHealth()
{
	if (Survey::recording)
		report(std::format("survey frames={} status={} pending={}", Survey::frames, Survey::status, Survey::gpu.pending));
	Survey::frames = 0;
}
static void surveyMenu()
{
	namespace S = Survey;
	ImGui::TextUnformatted("Source survey  |  Marker filters only affect the overlay");
	ImGui::Combo("Elevated markers", &S::display, "Off\0All elevated samples\0Likely snow and edges\0Likely snowy edges only\0");
	ImGui::TextUnformatted("Green  Likely snow     Cyan  Likely snowy edge     Amber  Uncertain");
	ImGui::TextUnformatted("Orange  Dark or tinted material     Purple  Too steep or narrow");
	ImGui::Text("%s  |  Last sample  %u green  %u cyan  %u amber  %u orange  %u purple",
		S::status, S::stats[10], S::stats[11], S::stats[8], S::stats[9], S::stats[7]);
	if (S::aim.kind)
		ImGui::Text("Last centre sample  %s  |  Rise %.0f  |  Normal Z %.2f  |  Cover %.2f  |  Brightness %.2f",
			S::names[S::aim.kind], S::aim.rise, S::aim.nz, S::aim.cover, S::aim.lightness);
	else
		ImGui::TextUnformatted("Last survey had no elevated sample within 90 pixels of centre.");
	ImGui::Checkbox("Log elevated survey every 2 seconds", &S::recording);
	ImGui::SameLine();
	if (ImGui::Button("Capture survey"))
		S::force = true;
	ImGui::Separator();
}
