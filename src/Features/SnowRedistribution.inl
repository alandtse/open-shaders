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
	constexpr UINT offerStride = sizeof(Node) + 6 * sizeof(float);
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
			return created(dev->CreateBuffer(&d, nullptr, buffer.put()), "CreateBuffer (bank grid)") &&
			       created(dev->CreateShaderResourceView(buffer.get(), &s, view.put()), "CreateShaderResourceView (bank grid)") &&
			       created(dev->CreateUnorderedAccessView(buffer.get(), &u, output.put()), "CreateUnorderedAccessView (bank grid)");
		}
	};
	static winrt::com_ptr<ID3D11ShaderResourceView> events;
	static bool reset = false;
	static constexpr float bank = 36, erosion = .5f, capture = 1, repose = .34f;
	static constexpr float finish = 3.f, persistence = 2.f, tails = 1.f;
	static constexpr float edgeBlend = 1.f, shape = 1.f, obstacleHold = 1.f;
	static constexpr float rounding = 1.f, settling = 1.f, diagonal = .75f, taper = 1.f, spread = 1.f, pockets = 1.f, feed = 1.f;
	static constexpr float supply = 1.f, retain = 1.f, erosionGuard = 1.f;
	static constexpr float openReserve = .30f;
	struct Solver
	{
		Grid state, offers, shaped;
		winrt::com_ptr<ID3D11ComputeShader> prepare, profile, step;
		winrt::com_ptr<ID3D11Buffer> cb;
		uint32_t world = 0;
		bool failed = false, valid = false, published = false;
		float last = kNoBankTick;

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
			if (!prepare || !profile || !step) {
				logger::error("[PhysicalSnow] Failed to compile snowbank shaders");
				return false;
			}
			if (!shaped.create(dev, offerStride) || !state.create(dev, sizeof(Node)) || !offers.create(dev, offerStride))
				return false;
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = sizeof(Params);
			d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (!created(dev->CreateBuffer(&d, nullptr, cb.put()), "CreateBuffer (bank constants)"))
				return false;
			failed = false;
			return true;
		}
		void withdraw()
		{
			published = false;
			last = kNoBankTick;
		}
		void invalidate()
		{
			withdraw();
			valid = false;
			world = 0;
		}

		void run(ID3D11DeviceContext* dc)
		{
			if (reset) {
				if (failed && options.snowbanks)
					*this = {};
				invalidate();
				reset = false;
			}
			if (globals::game::ui->GameIsPaused() || !groundSnowNear || banksHeld()) {
				last = kNoBankTick;
				return;
			}
			const auto frame = globals::state->frameCountAtomic.load();
			auto& h = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
			auto& windField = ScreenSpacePhysicalParticles::WindField::GetSingleton();
			auto* player = globals::game::player;
			float depth = globals::features::snowDeformation.settings.BlanketHeight;
			if (!options.snowbanks || !groundReady || !events || !surface.land ||
				!player || !ready || stampFrame != frame || renderFrame != frame || !surface.params.valid || !surface.views[3] ||
				!h.Ready() || !h.TransportBaseSRV() || !h.SRV() || !h.TerrainSurveySRV() || !h.OcclusionSRV() || !windField.Ready() ||
				!std::isfinite(depth) || depth < kMinSnowDepth || depth > SnowDeformation::kMaxBlanketHeight || globals::game::isVR || !init()) {
				withdraw();
				return;
			}
			if (valid && world != worldID)
				invalidate();
			float dt = advanceBankClock(clockTime, options.simulationSpeed, last);
			if (dt < 0)
				return;
			CS_GPU_PASS("PhysicalSnow::Snowbanks");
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
				surface.views[3], state.view.get(), events.get(), surface.views[0], surface.views[1], surface.views[2], h.TransportBaseSRV(), surface.land };
			ID3D11ShaderResourceView* empty[std::size(inputs)]{};
			ID3D11UnorderedAccessView* clear = nullptr;
			auto dispatch = [&](ID3D11ComputeShader* shader, ID3D11UnorderedAccessView* output,
								ID3D11ShaderResourceView** views, UINT count) {
				constexpr unsigned groupWidth = 8;
				static_assert(kGridWidth % groupWidth == 0);
				dc->CSSetShaderResources(0, count, views);
				dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				dc->CSSetShader(shader, nullptr, 0);
				dc->Dispatch(kGridWidth / groupWidth, kGridWidth / groupWidth, 1);
				dc->CSSetUnorderedAccessViews(0, 1, &clear, nullptr);
				dc->CSSetShaderResources(0, count, empty);
			};
			dispatch(prepare.get(), offers.output.get(), inputs, std::size(inputs));
			dc->CSSetShaderResources(25, ScreenSpacePhysicalParticles::WindField::kCascadeCount, empty);
			auto* input = offers.view.get();
			dispatch(profile.get(), shaped.output.get(), &input, 1);
			input = shaped.view.get();
			dispatch(step.get(), state.output.get(), &input, 1);
			dc->CSSetShader(nullptr, nullptr, 0);
			valid = true;
			published = true;
			world = worldID;
		}
	};
	static Solver solver;
}
void snowEventView(ID3D11Buffer* buffer, uint32_t start)
{
	DriftField::solver.withdraw();
	DriftField::events = nullptr;
	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	desc.Buffer.FirstElement = start;
	desc.Buffer.NumElements = kChannelCount * DriftField::nodes;
	if (FAILED(globals::d3d::device->CreateShaderResourceView(buffer, &desc, DriftField::events.put())))
		logger::error("[PhysicalSnow] Failed to create snowbank particle event view");
}
float shoulderRounding() { return DriftField::finish; }
float bankShape() { return DriftField::shape; }
float bankTransitionBlend() { return DriftField::edgeBlend; }
float bankRounding() { return DriftField::rounding; }
void clearRedistribution() { DriftField::solver.invalidate(); }
ID3D11ShaderResourceView* redistributionView(uint32_t world)
{
	auto& s = DriftField::solver;
	if (!options.snowbanks || DriftField::reset || !s.published || s.world != world || !DriftField::events ||
		!ready || !available() || !globals::features::screenSpacePhysicalParticles.IsEnabled())
		return nullptr;
	return s.state.view.get();
}
