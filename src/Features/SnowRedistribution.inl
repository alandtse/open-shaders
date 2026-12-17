// Included inside SnowTransport. State belongs to the same exterior field as the blanket.
#include "Features/SnowDriftTiming.h"
namespace DriftField
{
	constexpr unsigned nodes = kGridCells;
	struct Node
	{
		int x, y;
		float delta, z;
		uint32_t launches, hits;
		float loss, gain, edge, slump, speed, retention;
		uint32_t reason, links;
		float ground, roundedIn, limit, returned, limitChange, shelter, drawWeight, feedIn, windX, windY, tailIn, tailOut, supplyPath, supplyIn;
	};
	struct Params
	{
		int bx, by;
		float depth, dt;
		float cx, cy, extent, pockets;
		float wx, wy, waterExtent, waterReady;
		float mx, my, px, py;
		std::array<float, 4> wind;
		float bank, erosion, capture, repose;
		float settling, diagonal, taper, spread;
		float feed, supply, retain, erosionGuard;
		float openReserve, obstacleHold, persistence, tails;
	};
	static_assert(sizeof(Node) == 112 && sizeof(Params) == 144);
	struct Grid
	{
		winrt::com_ptr<ID3D11Buffer> buffer;
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		winrt::com_ptr<ID3D11UnorderedAccessView> output;
		bool create(ID3D11Device* dev, UINT stride)
		{
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = nodes * stride;
			d.StructureByteStride = stride;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			D3D11_SHADER_RESOURCE_VIEW_DESC s{};
			s.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			s.Buffer.NumElements = nodes;
			D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
			u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			u.Buffer.NumElements = nodes;
			return SUCCEEDED(dev->CreateBuffer(&d, nullptr, buffer.put())) &&
			       SUCCEEDED(dev->CreateShaderResourceView(buffer.get(), &s, view.put())) &&
			       SUCCEEDED(dev->CreateUnorderedAccessView(buffer.get(), &u, output.put()));
		}
	};
	static winrt::com_ptr<ID3D11ShaderResourceView> events;
	static bool freeze = false, reset = false;
	static int display = 0;
	static float rate = 1;
	static constexpr float bank = 36, erosion = .5f, capture = 1, repose = .34f;
	static constexpr float finish = 3.f, persistence = 2.f, tails = 1.f;
	static constexpr float edgeBlend = 1.f, shape = 1.f, obstacleHold = 1.f;
	static constexpr float rounding = 1.f, settling = 1.f, diagonal = .75f, taper = 1.f, spread = 1.f, pockets = 1.f, feed = 1.f;
	static constexpr float supply = 1.f, retain = 1.f, erosionGuard = 1.f;
	static constexpr float defaultOpenReserve = .30f;
	static constexpr float openReserve = defaultOpenReserve;
	static constexpr std::array<const char*, 9> reasons{ "active", "outside", "height", "material", "coverage", "mesh_cap", "water", "roof", "solid" };
	static bool captureMap = false;
	static const char* status = "Waiting for surface";
	struct Solver
	{
		Grid state, offers, shaped;
		winrt::com_ptr<ID3D11ComputeShader> prepare, profile, step;
		winrt::com_ptr<ID3D11Buffer> cb, readback;
		uint32_t world = 0, steps = 0;
		bool failed = false, pending = false, valid = false, reported = false;
		float last = -1, nextLog = 0, loss = 0, gain = 0, low = 0, high = 0;
		unsigned active = 0;
		bool saveMap = false;
		float windward = 0, lee = 0;
		uint32_t capturedStep = 0;
		float capturedRounding = 0;
		float lastReserve = 0, lastBudget = 0, capturedReserve = 0, capturedBudget = 0;
		float capturedFinish = 0, lastPersistence = 0, capturedPersistence = 0, lastTails = 0, capturedTails = 0;
		float capturedBlend = 0, capturedShape = 0, lastHold = 0, capturedHold = 0;
		void snapshot(ID3D11DeviceContext* dc)
		{
			if (pending || !valid)
				return;
			dc->CopyResource(readback.get(), state.buffer.get());
			saveMap = captureMap;
			captureMap = false;
			pending = true;
			capturedStep = steps;
			capturedRounding = rounding;
			capturedBlend = edgeBlend;
			capturedShape = shape;
			capturedHold = lastHold;
			capturedFinish = finish;
			capturedPersistence = lastPersistence;
			capturedTails = lastTails;
			capturedReserve = lastReserve;
			capturedBudget = lastBudget;
		}
		bool init()
		{
			if (failed)
				return false;
			if (cb)
				return true;
			failed = true;
			auto* dev = globals::d3d::device;
			const auto path = L"Data\\Shaders\\PhysicalSnow\\SnowRedistribution.hlsl";
			prepare.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(path, { { "PREPARE_SNOW", "1" } }, "cs_5_0", "PrepareSnow")));
			profile.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(path, { { "PROFILE_SNOW", "1" } }, "cs_5_0", "ProfileSnow")));
			step.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(path, {}, "cs_5_0", "StepSnow")));
			if (!prepare || !profile || !step || !shaped.create(dev, sizeof(Node) + 24) || !state.create(dev, sizeof(Node)) || !offers.create(dev, sizeof(Node) + 24))
				return false;
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = nodes * sizeof(Node);
			d.Usage = D3D11_USAGE_STAGING;
			d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (FAILED(dev->CreateBuffer(&d, nullptr, readback.put())))
				return false;
			d = {};
			d.ByteWidth = sizeof(Params);
			d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (FAILED(dev->CreateBuffer(&d, nullptr, cb.put())))
				return false;
			failed = false;
			report("redistribute ready nodes=65536 spacing=32");
			return true;
		}
		void invalidate()
		{
			valid = pending = saveMap = false;
			windward = lee = 0;
			last = -1;
			world = steps = active = 0;
			nextLog = loss = gain = low = high = 0;
		}
		void poll(ID3D11DeviceContext* dc)
		{
			if (!pending)
				return;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			HRESULT hr = dc->Map(readback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
				return;
			pending = false;
			if (FAILED(hr)) {
				report("redistribute readback failed");
				return;
			}
			auto* data = static_cast<const Node*>(mapped.pData);
			unsigned bad = 0, isolated = 0;
			float rounded = 0, returned = 0;
			unsigned fed = 0, supplied = 0, paths = 0;
			float fedAmount = 0, supplyAmount = 0;
			unsigned tapered = 0, over = 0, raised = 0, softened = 0, sheltered = 0;
			unsigned exposed = 0, thinOpen = 0, atFloor = 0;
			double openSum = 0;
			std::array<unsigned, 9> counts{};
			double balance = 0, tailIn = 0, tailOut = 0;
			struct Region
			{
				unsigned total = 0, banks = 0;
				float slumped = 0;
				Node peak{};
			};
			Region groups[3]{};
			struct Record
			{
				Node node;
				float smoothed;
			};
			std::vector<Record> selected;
			if (saveMap)
				selected.reserve(8000);
			active = 0;
			low = high = loss = gain = 0;
			for (unsigned i = 0; i < nodes; ++i) {
				auto& n = data[i];
				if (!std::isfinite(n.delta + n.loss + n.gain + n.z + n.edge + n.slump + n.speed + n.retention + n.roundedIn + n.ground + n.limit + n.returned + n.limitChange + n.shelter + n.drawWeight + n.feedIn + n.supplyPath + n.supplyIn + n.windX + n.windY + n.tailIn + n.tailOut)) {
					++bad;
					continue;
				}
				if (n.reason >= counts.size()) {
					++bad;
					continue;
				}
				++counts[n.reason];
				if (saveMap && n.reason != 1)
					selected.push_back({ n, SnowBankTransition::centreDelta(data, n, capturedRounding, capturedBlend, capturedShape, capturedFinish) });
				if (n.z > -90000) {
					if (std::abs(n.edge) <= .05f) {
						++exposed;
						openSum += n.delta;
						if (capturedBudget > 0 && n.delta < -.90f * capturedBudget)
							++thinOpen;
						if (capturedBudget > .01f && n.delta <= .01f - capturedBudget)
							++atFloor;
					}
					if (!n.links)
						++isolated;
					rounded += n.roundedIn;
					returned += n.returned;
					if (n.limitChange > .01f)
						++raised;
					if (n.limitChange < -.01f)
						++softened;
					if (n.shelter > .01f)
						++sheltered;
					if (n.feedIn > .0001f)
						++fed;
					fedAmount += n.feedIn;
					if (n.supplyPath > .001f)
						++paths;
					if (n.supplyIn > .0001f)
						++supplied;
					supplyAmount += n.supplyIn;
					tailIn += n.tailIn;
					tailOut += n.tailOut;
					if (n.limit + .01f < std::min(bank, 64.f - static_cast<float>(globals::features::snowDeformation.settings.BlanketHeight)))
						++tapered;
					if (n.delta > n.limit + .1f)
						++over;
					++active;
					auto& g = groups[n.edge > .05f ? 1 : n.edge < -.05f ? 2 :
																		  0];
					if (!g.total || n.delta > g.peak.delta)
						g.peak = n;
					++g.total;
					if (n.delta >= 10)
						++g.banks;
					g.slumped += n.slump;
				}
				low = std::min(low, n.delta);
				high = std::max(high, n.delta);
				loss += n.loss;
				gain += n.gain;
				balance += n.delta;
			}
			dc->Unmap(readback.get(), 0);
			report(std::format("redistribute world={:08X} steps={} rate={:.2f} display={} eligible={} exported={:.4f} imported={:.4f} netWindow={:.4f} min={:.3f} max={:.3f} invalid={}",
				world, capturedStep, rate, display, active, loss, gain, balance, low, high, bad));
			windward = groups[1].peak.delta;
			lee = groups[2].peak.delta;
			for (int i = 0; i < 3; i++) {
				const auto& g = groups[i];
				const auto& peak = g.peak;
				report(std::format("bank zone={} eligible={} above10={} slumpIn={:.3f} peak={:.2f} xy={},{} speed={:.1f} retention={:.2f} in={:.3f} out={:.3f}",
					std::array{ "open", "windward", "lee" }[i], g.total, g.banks, g.slumped, peak.delta, peak.x * 32, peak.y * 32, peak.speed, peak.retention, peak.gain, peak.loss));
			}
			report(std::format("gaps step={} height={} material={} coverage={} mesh_cap={} water={} roof={} solid={} isolated={} roundedIn={:.3f} smooth={:.2f} settling={:.2f} diagonal={:.2f}",
				capturedStep, counts[2], counts[3], counts[4], counts[5], counts[6], counts[7], counts[8], isolated, rounded, capturedRounding, settling, diagonal));
			report(std::format("profile step={} tapered={} aboveTarget={} returned={:.3f} taper={:.2f} width={:.2f} repose={:.2f}",
				capturedStep, tapered, over, returned, taper, spread, repose));
			report(std::format("pockets step={} response={:.2f} raised={} roofSoftened={} sheltered={}",
				capturedStep, pockets, raised, softened, sheltered));
			report(std::format("tails step={} incoming={:.6f} outgoing={:.6f}", capturedStep, tailIn, tailOut));
			report(std::format("feed step={} strength={:.2f} receiving={} redirected={:.4f}", capturedStep, feed, fed, fedAmount));
			report(std::format("supply step={} strength={:.2f} retention={:.2f} erosionGuard={:.2f} paths={} receiving={} amount={:.5f}",
				capturedStep, supply, retain, erosionGuard, paths, supplied, supplyAmount));
			report(std::format("blanket step={} reserve={:.2f} budget={:.3f} open={} thin={} atFloor={} meanChange={:.4f}",
				capturedStep, capturedReserve, capturedBudget, exposed, thinOpen, atFloor, openSum / std::max(1u, exposed)));
			if (saveMap) {
				saveMap = false;
				if (auto dir = logger::log_directory()) {
					auto name = std::format("SnowBanks-{}-{}.csv", std::time(nullptr), capturedStep);
					std::ofstream csv(*dir / name);
					csv << "world,step,x,y,surface_z,depth_change,zone,edge_strength,retention,wind_speed,received,sent,slump_in,status,links,land_z,rounded_in,smoothed_change,smoothing,local_limit,returned_out,limit_change,shelter_response,draw_weight,feed_in,supply_path,supply_in,open_reserve,erosion_budget,transition_blend,bank_shape,obstacle_hold,shoulder_rounding,pocket_persistence,drift_tails,downwind_x,downwind_y,tail_in,tail_out,live_coarse_cap,cap_sources,cap_checked,cap_clear,first_cap_layer,cap_known\n";
					for (const auto& [n, smoothed] : selected) {
						const auto cap = globals::features::snowDeformation.GetMeshClearance(world, n.x, n.y);
						const char* zone = "open";
						if (n.reason)
							zone = "excluded";
						else if (n.edge > .05f)
							zone = "windward";
						else if (n.edge < -.05f)
							zone = "lee";
						csv << std::format("{:08X},{},{},{},{:.2f},{:.6f},{},{:.6f},{:.3f},{:.2f},{:.4f},{:.4f},{:.4f},{},{},{:.2f},{:.4f},{:.6f},{:.3f},{:.3f},{:.4f},{:.3f},{:.3f},{:.3f},{:.5f},{:.4f},{:.5f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.6f},{:.6f},{:.7f},{:.7f},{:.6f},{},{},{},{},{}\n",
							world, capturedStep, n.x * 32, n.y * 32, n.z, n.delta, zone,
							std::abs(n.edge), n.retention, n.speed, n.gain, n.loss, n.slump, reasons[n.reason], n.links, n.ground, n.roundedIn, smoothed, capturedRounding, n.limit, n.returned, n.limitChange, n.shelter, n.drawWeight, n.feedIn, n.supplyPath, n.supplyIn, capturedReserve, capturedBudget, capturedBlend, capturedShape, capturedHold, capturedFinish, capturedPersistence, capturedTails, n.windX, n.windY, n.tailIn, n.tailOut,
							cap.cap, cap.sources, cap.checked, cap.clear, cap.layer, int(cap.known));
					}
					csv.close();
					report(std::format("bank snapshot={} rows={} success={} blend={:.2f} shape={:.2f} hold={:.2f} rounding={:.2f} persistence={:.2f} tails={:.2f}", name, selected.size(), bool(csv), capturedBlend, capturedShape, capturedHold, capturedFinish, capturedPersistence, capturedTails));
				}
			}
		}
		void run(ID3D11DeviceContext* dc)
		{
			if (reset) {
				invalidate();
				reset = false;
				report("redistribute reset");
			}
			poll(dc);
			if (captureMap && valid && world == worldID)
				snapshot(dc);
			const auto frame = globals::state->frameCountAtomic.load();
			auto& h = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
			auto& windField = ScreenSpacePhysicalParticles::WindField::GetSingleton();
			auto* player = globals::game::player;
			float depth = globals::features::snowDeformation.settings.BlanketHeight;
			if (!options.snowbanks || freeze || !groundReady ||
				!player || !ready || stampFrame != frame || renderFrame != frame || !surface.params.valid || !surface.views[3] ||
				!h.Ready() || !h.TransportBaseSRV() || !h.SRV() || !h.TerrainSurveySRV() || !h.OcclusionSRV() || !windField.Ready() ||
				!std::isfinite(depth) || depth < 1 || depth > 64 || globals::game::isVR || globals::game::ui->GameIsPaused()) {
				status = !options.snowbanks ? "Off" : freeze ? "Frozen" :
				                                               "Paused or waiting for wind and a raised blanket";
				last = -1;
				return;
			}
			if (!events) {
				last = -1;
				status = "Waiting for particle events";
				return;
			}
			if (failed || !init()) {
				status = "Redistribution setup failed";
				if (!reported) {
					report("redistribute ERROR shader or resource creation failed");
					reported = true;
				}
				return;
			}
			if (valid && world != worldID)
				invalidate();
			float dt = advanceBankClock(clockTime, rate, last);
			if (dt < 0)
				return;
			if (!valid) {
				const UINT zero[4]{};
				dc->ClearUnorderedAccessViewUint(state.output.get(), zero);
			}
			auto pos = player->GetPosition();
			auto& v = surface.params;
			bool water = h.WaterReady() && h.WaterSRV() && h.WaterHalfExtent() > 0;
			Params p{ v.bx, v.by, depth, dt, h.Center().x, h.Center().y, h.HalfExtent(), pockets,
				h.WaterCenter().x, h.WaterCenter().y, h.WaterHalfExtent(), water ? 1.f : 0.f,
				v.x, v.y, pos.x, pos.y, LocalWind::params(), bank, erosion, capture, repose, settling, diagonal, taper, spread, feed, supply, retain, erosionGuard, openReserve, obstacleHold, persistence, tails };
			windField.BindSimulation(dc);
			auto* constants = cb.get();
			dc->UpdateSubresource(constants, 0, nullptr, &p, 0, 0);
			dc->CSSetConstantBuffers(0, 1, &constants);
			dc->CSSetSamplers(0, 1, &surface.sampler);
			ID3D11ShaderResourceView* inputs[]{ h.OcclusionSRV(), h.TerrainSurveySRV(), h.SRV(), water ? h.WaterSRV() : nullptr,
				surface.views[3], state.view.get(), events.get(), surface.views[0], surface.views[1], surface.views[2], h.TransportBaseSRV() };
			ID3D11ShaderResourceView* empty[11]{};
			ID3D11UnorderedAccessView* clear = nullptr;
			auto* output = offers.output.get();
			dc->CSSetShaderResources(0, 11, inputs);
			dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			dc->CSSetShader(prepare.get(), nullptr, 0);
			dc->Dispatch(32, 32, 1);
			dc->CSSetUnorderedAccessViews(0, 1, &clear, nullptr);
			dc->CSSetShaderResources(0, 11, empty);
			dc->CSSetShaderResources(25, 4, empty);
			auto* input = offers.view.get();
			output = shaped.output.get();
			dc->CSSetShaderResources(0, 1, &input);
			dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			dc->CSSetShader(profile.get(), nullptr, 0);
			dc->Dispatch(32, 32, 1);
			dc->CSSetUnorderedAccessViews(0, 1, &clear, nullptr);
			dc->CSSetShaderResources(0, 1, empty);
			input = shaped.view.get();
			output = state.output.get();
			dc->CSSetShaderResources(0, 1, &input);
			dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			dc->CSSetShader(step.get(), nullptr, 0);
			dc->Dispatch(32, 32, 1);
			dc->CSSetUnorderedAccessViews(0, 1, &clear, nullptr);
			dc->CSSetShaderResources(0, 1, empty);
			dc->CSSetShader(nullptr, nullptr, 0);
			lastPersistence = p.persistence;
			lastTails = p.tails;
			lastHold = p.obstacleHold;
			lastReserve = p.openReserve;
			lastBudget = p.erosion * p.depth;
			valid = true;
			world = worldID;
			++steps;
			status = "Running";
			if (!pending && clockTime >= nextLog && ScreenSpacePhysicalParticles::SettingsUI::DeveloperMode()) {
				snapshot(dc);
				nextLog = clockTime + 2;
			}
		}
	};
	static Solver solver;
	static void menu()
	{
		ImGui::Text("Step %u", solver.steps);
		ImGui::Checkbox("Freeze changes", &freeze);
		ImGui::SliderFloat("Redistribution rate", &rate, .1f, 4.f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		ImGui::Combo("Redistribution markers", &display, "Off\0Erosion (outgoing)\0Deposition (incoming)\0Net depth change\0Obstacle zones\0Slumping\0Gap reasons\0Rounding\0Bank profile\0Pocket response\0");
		if (display == 4)
			ImGui::TextWrapped("Gold faces the wind. Purple marks the lee. Grey is open terrain.");
		else if (display == 5)
			ImGui::TextWrapped("Green shows snow received from an oversteep neighbour in the last step.");
		else if (display == 6)
			ImGui::TextWrapped("Grey active, red isolated, blue water, purple roof, gold solid or mesh cap, orange sparse snow, pink missing data. Missing land is CSV only. Nearby mesh caps get extra clearance checks. Save a CSV to inspect the live probes.");
		else if (display == 7)
			ImGui::TextWrapped("Cyan marks snow received while rounding peaks and hollows in the last step.");
		else if (display == 9)
			ImGui::TextWrapped("Gold shows extra room, purple sheltered pockets, cyan reduced roof limits and grey unchanged ground.");
		else if (display == 8)
			ImGui::TextWrapped("Gold marks a low shoulder, cyan the transition, grey full height and pink excess waiting for room.");
		else if (display)
			ImGui::TextWrapped("Orange shows loss and cyan shows gain. Grey indicates little change. This view takes priority over wind and elevated markers.");
		if (ImGui::Button("Reset redistributed snow"))
			reset = true;
		ImGui::Text("%s  |  %u cells  |  depth change %.2f to %+.2f", status, solver.active, solver.low, solver.high);
		ImGui::Text("Peak depth change   Windward %+.2f   Lee %+.2f", solver.windward, solver.lee);
		if (solver.valid && ImGui::Button("Save snowbank CSV"))
			captureMap = true;
		ImGui::Separator();
	}
}
void snowEventView(ID3D11Buffer* buffer, uint32_t start)
{
	DriftField::events = nullptr;
	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	desc.Buffer.FirstElement = start;
	desc.Buffer.NumElements = 2 * DriftField::nodes;
	if (FAILED(globals::d3d::device->CreateShaderResourceView(buffer, &desc, DriftField::events.put())))
		report("redistribute ERROR particle event view");
}
float shoulderRounding() { return DriftField::finish; }
float bankShape() { return DriftField::shape; }
float bankTransitionBlend() { return DriftField::edgeBlend; }
float bankRounding() { return DriftField::rounding; }
void clearRedistribution() { DriftField::solver.invalidate(); }
ID3D11ShaderResourceView* redistributionView(uint32_t world)
{
	auto& s = DriftField::solver;
	return options.snowbanks && !DriftField::reset && s.valid && s.world == world ? s.state.view.get() : nullptr;
}
