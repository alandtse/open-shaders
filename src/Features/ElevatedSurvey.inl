// Included in SnowTransport. The post-world pass owns the bindings until SSPP restores the context.
namespace Survey
{
	using namespace ElevatedSnow;
	static constexpr int spacing = 5;
	static constexpr float minViewExtent = 4.f;
	static constexpr float maxScanAge = .6f, scanInterval = .25f;
	static constexpr float minRoofRise = 48.f, minSlopeNormal = .48f;
	static constexpr float minReflectance = .35f, minSnowCover = .22f;
	static constexpr float referenceSnowDensity = 500.f;
	struct Resources
	{
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> cs;
		winrt::com_ptr<ID3D11Buffer> cb, samples, staging;

		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11SamplerState> sampler;
		bool failed = false, pending = false;
		float nextScan = 0, capturedAt = 0, capturedStep = 0;
		unsigned capturedRevision = 0;
		int capturedStride = 0;
		float capturedX = 0, capturedY = 0;
		bool feed = false;
		std::vector<Sample> snapshot;

		bool init()
		{
			if (failed)
				return false;
			shaders.Update([this](Util::AsyncShaderSet& a_set) {
				a_set.Add<ID3D11ComputeShader>(cs, L"Data\\Shaders\\PhysicalSnow\\ElevatedSurvey.hlsl", { { "SURVEY_CS", "1" } }, "SurveyCS");
			});
			if (!cs)
				return false;
			if (sampler)
				return true;
			auto* dev = globals::d3d::device;
			if (!dev)
				return false;
			failed = true;
			D3D11_BUFFER_DESC b{};
			b.ByteWidth = sizeof(Params);
			b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (!created(dev->CreateBuffer(&b, nullptr, cb.put()), "CreateBuffer (survey constants)"))
				return false;
			b.ByteWidth = sizeof(Sample) * count;
			b.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			b.StructureByteStride = sizeof(Sample);
			if (!created(dev->CreateBuffer(&b, nullptr, samples.put()), "CreateBuffer (survey samples)"))
				return false;
			D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
			uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uv.Buffer.NumElements = count;
			if (!created(dev->CreateUnorderedAccessView(samples.get(), &uv, uav.put()), "CreateUnorderedAccessView (survey)"))
				return false;
			b = {};
			b.ByteWidth = sizeof(Sample) * count;
			b.Usage = D3D11_USAGE_STAGING;
			b.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (!created(dev->CreateBuffer(&b, nullptr, staging.put()), "CreateBuffer (survey readback)"))
				return false;
			D3D11_SAMPLER_DESC sd{};
			sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			sd.MaxAnisotropy = 1;
			sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
			if (!created(dev->CreateSamplerState(&sd, sampler.put()), "CreateSamplerState (survey)"))
				return false;
			failed = false;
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
				logger::error("[PhysicalSnow] Survey readback failed {:#x}", uint32_t(hr));
				return;
			}
			auto data = static_cast<const Sample*>(mapped.pData);
			feed = feed && Loft::active && capturedRevision == Loft::cache.revision && clockTime - capturedAt < maxScanAge;
			if (feed)
				std::copy_n(data, count, snapshot.data());
			dc->Unmap(staging.get(), 0);
			if (feed)
				Loft::cache.refresh(snapshot.data(), capturedAt, capturedStep, capturedStride, capturedX, capturedY);
		}
	};
	static Resources gpu;
	/** Roof samples are only kept where Snow Cover lays snow. */
	static bool hasSource()
	{
		const auto* player = globals::game::player;
		return player && globals::features::snowCover.MayCover(player->GetPosition(), kReach, kRoofRise);
	}
	static void run(ID3D11DeviceContext* dc, ID3D11Buffer* camera, float width, float height)
	{
		gpu.poll(dc);
		if (!Loft::active || !ready || gpu.pending || clockTime < gpu.nextScan ||
			renderFrame != globals::state->frameCountAtomic.load() || !globals::game::player)
			return;
		auto& h = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
		if (!camera || !h.Ready() || !h.OcclusionSRV() || !h.TerrainSurveySRV() || width < minViewExtent || height < minViewExtent || !gpu.init())
			return;
		CS_GPU_PASS("PhysicalSnow::ElevatedSurvey");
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
		p.minRise = minRoofRise;
		p.minNormal = minSlopeNormal;
		p.stride = float(spacing);
		p.albedoGate = minReflectance;
		p.snowGate = minSnowCover;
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
			p.freshSnowReach = world.FreshSnowReach;
			p.accumulation = frame.TimeSnowing * frame.TimeSnowing * frame.TimeSnowing * std::max(referenceSnowDensity, frame.SnowingDensity) / referenceSnowDensity;
			p.minAngle = world.MinAngle;
			p.maxAngle = world.MaxAngle;
			p.fadeStart = world.WeatherFadeStart;
			p.fadeEnd = world.WeatherFadeEnd;
			p.fires = std::min(maxFires, frame.fireMelt.Count);
			p.strength = frame.fireMelt.Strength;
			p.fireScale = frame.fireMelt.RadiusScale;
			static_assert(sizeof(p.spheres) == sizeof(frame.fireMelt.Spheres));
			std::memcpy(p.spheres, frame.fireMelt.Spheres, sizeof(p.spheres));
		}
		auto* depth = globals::deferred->sceneDepthFinal ? Util::GetCurrentSceneDepthSRV() : nullptr;
		auto* colour = depth ? Util::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[ALBEDO].SRV) : nullptr;
		p.depthReady = depth ? 1.f : 0.f;
		p.albedoReady = colour ? 1.f : 0.f;
		ID3D11ShaderResourceView* views[]{ h.OcclusionSRV(), h.TerrainSurveySRV(), p.waterReady ? h.WaterSRV() : nullptr, map, depth, colour };
		auto* cb = gpu.cb.get();
		auto* sampler = gpu.sampler.get();
		auto* output = gpu.uav.get();
		dc->UpdateSubresource(cb, 0, nullptr, &p, 0, 0);
		ID3D11ShaderResourceView* empty[std::size(views)]{};
		dc->CSSetConstantBuffers(0, 1, &cb);
		dc->CSSetConstantBuffers(12, 1, &camera);
		dc->CSSetSamplers(0, 1, &sampler);
		dc->CSSetShaderResources(0, static_cast<UINT>(std::size(views)), views);
		dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		dc->CSSetShader(gpu.cs.get(), nullptr, 0);
		constexpr unsigned groupWidth = 8;
		static_assert(widthInSamples % groupWidth == 0);
		dc->Dispatch(widthInSamples / groupWidth, widthInSamples / groupWidth, 1);
		output = nullptr;
		dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		dc->CSSetShaderResources(0, static_cast<UINT>(std::size(views)), empty);
		dc->CSSetShader(nullptr, nullptr, 0);
		const auto pos = globals::game::player->GetPosition();
		gpu.snapshot.resize(count);
		gpu.feed = Loft::active && depth && colour && map;
		gpu.capturedX = pos.x;
		gpu.capturedY = pos.y;
		gpu.capturedAt = clockTime;
		gpu.capturedStep = p.texel * p.stride;
		gpu.capturedStride = spacing;
		gpu.capturedRevision = Loft::cache.revision;
		dc->CopyResource(gpu.staging.get(), gpu.samples.get());
		gpu.nextScan = clockTime + scanInterval;
		gpu.pending = true;
	}
}
void surveyDraw(ID3D11DeviceContext* dc, ID3D11Buffer* camera, float width, float height)
{
	try {
		DriftField::solver.run(dc);
	} catch (const std::exception& e) {
		DriftField::solver.withdraw();
		DriftField::solver.failed = true;
		logger::error("[PhysicalSnow] Redistribution failed: {}", e.what());
	}
	try {
		Survey::run(dc, camera, width, height);
	} catch (const std::exception& e) {
		Survey::gpu.failed = true;
		logger::error("[PhysicalSnow] Survey failed: {}", e.what());
	}
}
void surveyClear()
{
	DriftField::solver.shaders.Cancel();
	Survey::gpu.shaders.Cancel();
	DriftField::solver = {};
	Loft::reset();
	Survey::gpu = {};
}
