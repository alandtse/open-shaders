#include "ActorCoatings.h"
#include "CoatingCapacity.h"
#include "Features/ScreenSpacePhysicalParticles/Collision/ActorCollisionProvider.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Profiler.h"
#include "Utils/D3D.h"
#include "Utils/MathUtils.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		// ActorCoatings.hlsl washes above the same height; a mismatch skips passes that still have paint to wash.
		constexpr float kMinimumWaterHeight = -1e20F;

		// True between setup and restore of geometry holding a coating surface; every indexed draw reads it.
		bool coatedDraw = false;

		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t flags)
			{
				func(shader, pass, flags);
				coatedDraw = ActorCoatings::GetSingleton().BeginDraw(pass->geometry);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSLightingShader_RestoreGeometry
		{
			static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t flags)
			{
				coatedDraw = false;
				func(shader, pass, flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct ID3D11DeviceContext_DrawIndexed
		{
			static void thunk(ID3D11DeviceContext* context, UINT count, UINT start, INT base)
			{
				if (coatedDraw) [[unlikely]]
					ActorCoatings::GetSingleton().PrepareDraw(context, count, start, base);
				func(context, count, start, base);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct ID3D11DeviceContext_DrawIndexedInstanced
		{
			static void thunk(ID3D11DeviceContext* context, UINT count, UINT instances, UINT start, INT base, UINT firstInstance)
			{
				if (coatedDraw) [[unlikely]]
					ActorCoatings::GetSingleton().PrepareDraw(context, count, start, base);
				func(context, count, instances, start, base, firstInstance);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void ActorCoatings::InstallHooks()
	{
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		stl::write_vfunc<0x7, BSLightingShader_RestoreGeometry>(RE::VTABLE_BSLightingShader[0]);
	}

	void ActorCoatings::InstallDrawHooks()
	{
		static bool installed = false;
		if (installed || !globals::d3d::context)
			return;
		installed = true;
		stl::detour_vfunc<12, ID3D11DeviceContext_DrawIndexed>(globals::d3d::context);
		if (globals::game::isVR)
			stl::detour_vfunc<20, ID3D11DeviceContext_DrawIndexedInstanced>(globals::d3d::context);
	}

	Core::EventRouteHandle ActorCoatings::Register()
	{
		auto& runtime = Core::ParticleRuntime::GetSingleton();
		Core::EventConsumerDesc desc{};
		desc.name = "SSPP.ActorCoatings";
		desc.ownerFeature = runtime.RegisterFeature(desc.name);
		eventRoute = runtime.RegisterGPUEventConsumer(desc, this);
		return eventRoute;
	}

	bool ActorCoatings::IsReady() const noexcept
	{
		return !setupFailed && coatingRTV && ageCS && mapCS && referenceVS && lookupGS && lookupPS && lookupSRV;
	}

	void ActorCoatings::SetupCoatings()
	{
		auto* device = globals::d3d::device;
		shaders.Update([this](Util::AsyncShaderSet& a_set) {
			a_set.Add<ID3D11ComputeShader>(ageCS, L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Actors\\ActorCoatings.hlsl", { { "AGE", "1" } }, "Age");
			a_set.Add<ID3D11ComputeShader>(mapCS, L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Actors\\ActorLookup.hlsl", { { "PAINTLOOKUP", "1" } }, "Paint");
			a_set.Add<ID3D11VertexShader>(referenceVS, L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Actors\\ActorReferenceVS.hlsl", { { "VSHADER", "1" } });
			a_set.Add<ID3D11GeometryShader>(lookupGS, L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Actors\\ActorLookup.hlsl", { { "LOOKUPGS", "1" } }, "CaptureGS");
			a_set.Add<ID3D11PixelShader>(lookupPS, L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Actors\\ActorLookup.hlsl", { { "LOOKUPPS", "1" } }, "CapturePS");
		});
		Setup();
		if (coatings) {
			ResizeSurfaces(RequiredSurfaces(surfaceSpan));
			EnsureLookup();
			return;
		}
		coatingCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CoatingParameters>(), "SSPP::CoatingUpdate");
		coordinateCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<std::array<UINT, 4>>(), "SSPP::CoatingCoordinates");
		surfaceBuffer = std::make_unique<Buffer>(StructuredBufferDesc<SurfaceGPU>(kSurfaces, false, true), nullptr, "SSPP::Surfaces");
		activity = std::make_unique<Buffer>(StructuredBufferDesc<std::uint32_t>(kSurfaces * kActivityTilesPerSurface, true, false), nullptr, "SSPP::CoatingActivity");
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_UNKNOWN;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = kSurfaces;
		surfaceBuffer->CreateSRV(srv);
		srv.Buffer.NumElements = kSurfaces * kActivityTilesPerSurface;
		activity->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_UNKNOWN;
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = kSurfaces * kActivityTilesPerSurface;
		activity->CreateUAV(uav);
		const UINT zero[4]{};
		globals::d3d::context->ClearUnorderedAccessViewUint(activity->uav.get(), zero);
		constexpr UINT grainSize = 256;
		std::vector<std::uint8_t> grain(grainSize * grainSize * 2);
		const auto noise = [](UINT x, UINT y, UINT period) {
			UINT h = (x % period) * 374761393u + (y % period) * 668265263u;
			h = (h ^ (h >> 13)) * 1274126177u;
			h ^= h >> 16;
			return float(h & 65535) / 65535.0F;
		};
		for (UINT y = 0; y < grainSize; ++y)
			for (UINT x = 0; x < grainSize; ++x) {
				float value = 0, weight = 0;
				for (UINT scale : { 2u, 8u, 32u }) {
					float fx = float(x % scale) / scale, fy = float(y % scale) / scale;
					fx = fx * fx * (3 - 2 * fx);
					fy = fy * fy * (3 - 2 * fy);
					const UINT ix = x / scale, iy = y / scale, period = grainSize / scale;
					float v = std::lerp(std::lerp(noise(ix, iy, period), noise(ix + 1, iy, period), fx),
						std::lerp(noise(ix, iy + 1, period), noise(ix + 1, iy + 1, period), fx), fy);
					const float w = scale == 2 ? .65F : scale == 8 ? .25F :
					                                                 .1F;
					value += v * w;
					weight += w;
				}
				grain[(y * grainSize + x) * 2] = static_cast<std::uint8_t>(std::clamp((value / weight - .5F) * 2.0F + .42F, 0.0F, 1.0F) * 255);
			}
		std::uint32_t seed = 0x51A77E;
		const auto random = [&]() { seed = seed * 1664525u + 1013904223u; return float(seed >> 8) / 16777216.0F; };
		for (unsigned drop = 0; drop < 550; ++drop) {
			const float cx = random() * grainSize, cy = random() * grainSize;
			const float radius = .8F + std::pow(random(), 3.0F) * 5.5F;
			const float stretch = drop % 19 == 0 ? 3.0F : 1.0F + random() * .45F;
			const float angle = random() * 6.2831853F, cs = std::cos(angle), sn = std::sin(angle);
			const int bound = static_cast<int>(std::ceil(radius * stretch + 1));
			for (int y = -bound; y <= bound; ++y)
				for (int x = -bound; x <= bound; ++x) {
					const int px = static_cast<int>(cx) + x, py = static_cast<int>(cy) + y;
					const float dx = px + .5F - cx, dy = py + .5F - cy;
					const float u = (dx * cs + dy * sn) / stretch, v = -dx * sn + dy * cs;
					const float coverage = std::clamp(radius + .5F - std::sqrt(u * u + v * v), 0.0F, 1.0F);
					auto& pixel = grain[((py & 255) * grainSize + (px & 255)) * 2 + 1];
					pixel = std::max(pixel, static_cast<std::uint8_t>(coverage * 255));
				}
		}
		D3D11_TEXTURE2D_DESC gd{};
		gd.Width = gd.Height = grainSize;
		gd.ArraySize = 1;
		gd.SampleDesc.Count = 1;
		gd.Format = DXGI_FORMAT_R8G8_UNORM;
		gd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		gd.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
		DX::ThrowIfFailed(device->CreateTexture2D(&gd, nullptr, snowGrain.put()));
		Util::SetResourceName(snowGrain.get(), "SSPP::CoatingGrain");
		DX::ThrowIfFailed(device->CreateShaderResourceView(snowGrain.get(), nullptr, snowGrainSRV.put()));
		Util::SetResourceName(snowGrainSRV.get(), "SSPP::CoatingGrain SRV");
		globals::d3d::context->UpdateSubresource(snowGrain.get(), 0, nullptr, grain.data(), grainSize * 2, 0);
		globals::d3d::context->GenerateMips(snowGrainSRV.get());

		const auto makeBuffer = [&](UINT stride, UINT count, const char* name) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = stride * count;
			bd.StructureByteStride = stride;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			auto buffer = std::make_unique<Buffer>(bd, nullptr, name);
			srv.Buffer.NumElements = uav.Buffer.NumElements = count;
			buffer->CreateSRV(srv);
			buffer->CreateUAV(uav);
			globals::d3d::context->ClearUnorderedAccessViewUint(buffer->uav.get(), zero);
			return buffer;
		};
		lastProduced = makeBuffer(4, kBrushes, "SSPP::CoatingEventHistory");
		counts = Util::CreateRawBuffer(20, D3D11_BIND_UNORDERED_ACCESS, 0, "SSPP::PaintCounts");

		D3D11_DEPTH_STENCIL_DESC dd{};
		dd.DepthEnable = true;
		dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		dd.DepthFunc = D3D11_COMPARISON_LESS;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&dd, lookupDepthState.put()));
		Util::SetResourceName(lookupDepthState.get(), "SSPP::CoatingLookupDepthState");

		const auto makeBindings = [&](UINT count, const char* name) {
			auto buffer = std::make_unique<Buffer>(StructuredBufferDesc<UINT>(count, false, false), nullptr, name);
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_UNKNOWN;
			view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			view.Buffer.NumElements = count;
			buffer->CreateSRV(view);
			std::vector<UINT> empty(count, Core::kInvalidRoute);
			globals::d3d::context->UpdateSubresource(buffer->resource.get(), 0, nullptr, empty.data(), 0, 0);
			return buffer;
		};
		lookupBindings = makeBindings(kLookups, "SSPP::LookupBindings");
		meshBindings = makeBindings(SSPP_ACTOR_COLLISION_ACTORS * kSurfaces, "SSPP::MeshBindings");
		ResizeSurfaces(RequiredSurfaces(0));
		EnsureLookup();
		UpdateSurfaces();
	}

	std::uint32_t ActorCoatings::RequiredSurfaces(std::uint32_t demand) const
	{
		const auto actors = std::clamp(globals::features::screenSpacePhysicalParticles.settings.actorCoatingCount, 1, SSPP_RESIDENT_ACTORS);
		const std::uint32_t occupiedEnd = (surfaceSpan + kSurfacesPerActor - 1) / kSurfacesPerActor * kSurfacesPerActor;
		const auto maximum = std::max(static_cast<std::uint32_t>(actors) * kSurfacesPerActor, occupiedEnd);
		return CoatingSurfaceCapacity(surfaceCapacity.load(), std::max(demand, occupiedEnd), maximum);
	}

	void ActorCoatings::GrowSurfaces()
	{
		std::uint32_t demand = 0;
		for (const auto& surface : surfaces)
			demand += surface.geometry != nullptr;
		for (const auto& pose : poses)
			demand += pose.slot >= kSurfaces;
		const auto capacity = RequiredSurfaces(demand);
		if (growthFailed || capacity <= surfaceCapacity.load())
			return;
		try {
			ResizeSurfaces(capacity);
		} catch (const std::exception& error) {
			growthFailed = true;
			logger::error("[SSPP] Actor coating surfaces stay at {}: {}", surfaceCapacity.load(), error.what());
		}
	}

	void ActorCoatings::ResizeSurfaces(std::uint32_t capacity)
	{
		if (capacity == surfaceCapacity.load())
			return;
		auto* device = globals::d3d::device;
		auto* context = globals::d3d::context;
		winrt::com_ptr<ID3D11Texture2D> paint, anchors;
		winrt::com_ptr<ID3D11ShaderResourceView> paintSRV, anchorsSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> paintUAV, anchorsUAV;
		winrt::com_ptr<ID3D11RenderTargetView> paintRTV;
		D3D11_TEXTURE2D_DESC td{};
		td.Width = td.Height = kResolution;
		td.ArraySize = capacity;
		td.MipLevels = td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_R32G32_FLOAT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		DX::ThrowIfFailed(device->CreateTexture2D(&td, nullptr, paint.put()));
		Util::SetResourceName(paint.get(), "SSPP::Coatings");
		DX::ThrowIfFailed(device->CreateShaderResourceView(paint.get(), nullptr, paintSRV.put()));
		Util::SetResourceName(paintSRV.get(), "SSPP::Coatings SRV");
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(paint.get(), nullptr, paintUAV.put()));
		Util::SetResourceName(paintUAV.get(), "SSPP::Coatings UAV");
		DX::ThrowIfFailed(device->CreateRenderTargetView(paint.get(), nullptr, paintRTV.put()));
		Util::SetResourceName(paintRTV.get(), "SSPP::Coatings RTV");
		const float clear[4]{};
		const UINT zero[4]{};
		context->ClearRenderTargetView(paintRTV.get(), clear);
		td.Format = DXGI_FORMAT_R32_UINT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		DX::ThrowIfFailed(device->CreateTexture2D(&td, nullptr, anchors.put()));
		Util::SetResourceName(anchors.get(), "SSPP::CoatingAttachments");
		DX::ThrowIfFailed(device->CreateShaderResourceView(anchors.get(), nullptr, anchorsSRV.put()));
		Util::SetResourceName(anchorsSRV.get(), "SSPP::CoatingAttachments SRV");
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(anchors.get(), nullptr, anchorsUAV.put()));
		Util::SetResourceName(anchorsUAV.get(), "SSPP::CoatingAttachments UAV");
		context->ClearUnorderedAccessViewUint(anchorsUAV.get(), zero);
		auto pending = std::make_unique<Buffer>(StructuredBufferDesc<std::array<UINT, 2>>(capacity * kResolution * kResolution, true, false), nullptr, "SSPP::LookupDeposits");
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = capacity * kResolution * kResolution;
		pending->CreateUAV(uav);
		context->ClearUnorderedAccessViewUint(pending->uav.get(), zero);
		const UINT retained = std::min(capacity, surfaceCapacity.load());
		for (UINT i = 0; i < retained; ++i) {
			context->CopySubresourceRegion(paint.get(), i, 0, 0, 0, coatings.get(), i, nullptr);
			context->CopySubresourceRegion(anchors.get(), i, 0, 0, 0, attachments.get(), i, nullptr);
		}
		if (retained) {
			const D3D11_BOX bytes{ 0, 0, 0, retained * kResolution * kResolution * 8, 1, 1 };
			context->CopySubresourceRegion(pending->resource.get(), 0, 0, 0, 0, deposits->resource.get(), 0, &bytes);
		}
		sliceRTVs = {};
		depositSlices = {};
		for (UINT i = 0; i < capacity; ++i) {
			D3D11_RENDER_TARGET_VIEW_DESC rd{};
			rd.Format = DXGI_FORMAT_R32G32_FLOAT;
			rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			rd.Texture2DArray = { 0, i, 1 };
			DX::ThrowIfFailed(device->CreateRenderTargetView(paint.get(), &rd, sliceRTVs[i].put()));
			Util::SetResourceName(sliceRTVs[i].get(), "SSPP::Coatings RTV %u", i);
			uav.Buffer.FirstElement = i * kResolution * kResolution;
			uav.Buffer.NumElements = kResolution * kResolution;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(pending->resource.get(), &uav, depositSlices[i].put()));
			Util::SetResourceName(depositSlices[i].get(), "SSPP::CoatingDeposits UAV %u", i);
		}
		coatings = std::move(paint);
		coatingSRV = std::move(paintSRV);
		coatingUAV = std::move(paintUAV);
		coatingRTV = std::move(paintRTV);
		attachments = std::move(anchors);
		attachmentSRV = std::move(anchorsSRV);
		attachmentUAV = std::move(anchorsUAV);
		deposits = std::move(pending);
		surfaceCapacity = capacity;
	}

	void ActorCoatings::ClearSurface(std::uint32_t slot)
	{
		auto* context = globals::d3d::context;
		const float clear[4]{};
		const UINT zero[4]{};
		context->ClearRenderTargetView(sliceRTVs[slot].get(), clear);
		context->ClearUnorderedAccessViewUint(depositSlices[slot].get(), zero);
		const std::array<std::uint32_t, 16> idle{};
		const D3D11_BOX range{ slot * 64, 0, 0, (slot + 1) * 64, 1, 1 };
		context->UpdateSubresource(activity->resource.get(), 0, &range, idle.data(), 0, 0);
	}

	void ActorCoatings::EnsureLookup()
	{
		UINT needed = 1;
		for (UINT i = 0; i < kLookups; ++i)
			if (lookups[i].used)
				needed = i + 1;
		if (needed <= lookupCapacity.load())
			return;
		UINT capacity = 1;
		while (capacity < needed) capacity *= 2;
		capacity = std::min(capacity, kLookups);
		auto* device = globals::d3d::device;
		lookupSRV = nullptr;
		lookupRTV = nullptr;
		lookup = nullptr;
		lookupDSV = nullptr;
		lookupDepth = nullptr;
		lookupRTVs = {};
		D3D11_TEXTURE2D_DESC td{};
		td.MipLevels = 1;
		td.SampleDesc.Count = 1;
		td.Width = SSPP_LOOKUP_WIDTH;
		td.Height = SSPP_LOOKUP_HEIGHT;
		td.ArraySize = capacity;
		td.Format = DXGI_FORMAT_R32_UINT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		DX::ThrowIfFailed(device->CreateTexture2D(&td, nullptr, lookup.put()));
		Util::SetResourceName(lookup.get(), "SSPP::CoatingLookup");
		DX::ThrowIfFailed(device->CreateShaderResourceView(lookup.get(), nullptr, lookupSRV.put()));
		Util::SetResourceName(lookupSRV.get(), "SSPP::CoatingLookup SRV");
		DX::ThrowIfFailed(device->CreateRenderTargetView(lookup.get(), nullptr, lookupRTV.put()));
		Util::SetResourceName(lookupRTV.get(), "SSPP::CoatingLookup RTV");
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_D16_UNORM;
		td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
		DX::ThrowIfFailed(device->CreateTexture2D(&td, nullptr, lookupDepth.put()));
		Util::SetResourceName(lookupDepth.get(), "SSPP::CoatingLookupDepth");
		DX::ThrowIfFailed(device->CreateDepthStencilView(lookupDepth.get(), nullptr, lookupDSV.put()));
		Util::SetResourceName(lookupDSV.get(), "SSPP::CoatingLookupDepth DSV");
		for (UINT i = 0; i < capacity; ++i) {
			D3D11_RENDER_TARGET_VIEW_DESC target{};
			target.Format = DXGI_FORMAT_R32_UINT;
			target.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			target.Texture2DArray.ArraySize = 1;
			target.Texture2DArray.FirstArraySlice = i;
			DX::ThrowIfFailed(device->CreateRenderTargetView(lookup.get(), &target, lookupRTVs[i].put()));
			Util::SetResourceName(lookupRTVs[i].get(), "SSPP::CoatingLookup RTV %u", i);
		}
		lookupCapacity = capacity;
		InvalidateLookup();
	}

	void ActorCoatings::UpdateSurfaces()
	{
		std::fill_n(surfaceRecords.begin(), surfaceSpan, SurfaceGPU{});
		occupied = surfaceSpan = 0;
		agingDue = false;
		unsigned rebases = 0;
		std::array<UINT, SSPP_RESIDENT_ACTORS> painted{};
		UINT paintedCount = 0;
		std::array<const Pose*, SSPP_ACTOR_COLLISION_ACTORS> active{};
		for (const auto& pose : poses)
			if (pose.actorIndex < active.size())
				active[pose.actorIndex] = &pose;
		for (unsigned i = 0; i < surfaceCapacity.load(); ++i) {
			const auto& surface = surfaces[i];
			if (!surface.geometry)
				continue;
			const auto* pose = surface.actorIndex < active.size() ? active[surface.actorIndex] : nullptr;
			auto& scale = decayScales[i];
			const auto snowClock = surface.bareSkin ? kSkinSnowClock : kSnowClock;
			scale = float2{ static_cast<float>(std::exp(surface.decayOrigin[kBloodClock] - decayTime[kBloodClock])), static_cast<float>(std::exp(surface.decayOrigin[snowClock] - decayTime[snowClock])) };
			rebase[i] = ((scale.x < .001F || scale.y < .001F) && rebases < 8) || scale.x < Util::kDegenerateScaleEpsilon || scale.y < Util::kDegenerateScaleEpsilon;
			rebases += rebase[i];
			surfaceRecords[i] = { { surface.generation, surface.actor, 1, surface.actorIndex }, { pose ? pose->waterHeight : -1e30F, scale.x, scale.y, rebase[i] ? 1.0F : 0.0F } };
			const auto size = meshes[surface.mesh].unitsPerUV;
			const float worldScale = std::abs(surface.geometry->world.scale);
			surfaceRecords[i].worldUVSize = float4{ size.x * worldScale, size.y * worldScale, surface.bareSkin ? skinSnowMelt.driedAmount : kFadedSnow, 0 };
			agingDue |= rebase[i] || surfaceRecords[i].water.x > kMinimumWaterHeight;
			if (paintedCount < painted.size() && std::find(painted.begin(), painted.begin() + paintedCount, surface.actor) == painted.begin() + paintedCount)
				painted[paintedCount++] = surface.actor;
			surfaceSpan = i + 1;
			++occupied;
		}
		paintedActorCount = paintedCount;
		recordsPending = true;
		published[0] = occupied;
		published[1] = rejected;
	}

	void ActorCoatings::UploadSurfaces()
	{
		if (!std::exchange(recordsPending, false))
			return;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		auto* context = globals::d3d::context;
		DX::ThrowIfFailed(context->Map(surfaceBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
		std::memcpy(mapped.pData, surfaceRecords.data(), sizeof(surfaceRecords));
		context->Unmap(surfaceBuffer->resource.get(), 0);
	}

	void ActorCoatings::Reconcile()
	{
		std::uint32_t changedActors = 0;
		bool meshReleased = false;
		const auto changed = [&](UINT index) { if (index < SSPP_ACTOR_COLLISION_ACTORS) changedActors |= 1U << index; };
		for (auto& surface : std::span(surfaces).first(surfaceCapacity.load())) {
			surface.seen = surface.geometry &&
			               std::ranges::any_of(residents, [&](const Resident& actor) { return actor.actor == surface.actor && actor.root == surface.root && actor.collisionIndex == Core::kInvalidRoute; });
			if (surface.seen && surface.actorIndex != Core::kInvalidRoute) {
				changed(surface.actorIndex);
				surface.actorIndex = Core::kInvalidRoute;
			}
		}
		for (auto& pose : poses) {
			pose.slot = Core::kInvalidRoute;
			auto found = surfaceSlots.find(pose.geometry.get());
			if (found == surfaceSlots.end())
				continue;
			auto& surface = surfaces[found->second];
			if (surface.actor != pose.actor || surface.root != pose.root || surface.skin != pose.skin || surface.skinPartition != pose.skinPartition || surface.bareSkin != pose.bareSkin)
				continue;
			if (surface.reference != pose.reference) {
				surface.reference = pose.reference;
				changed(pose.actorIndex);
			}
			surface.seen = true;
			pose.slot = found->second;
			if (surface.actorIndex != pose.actorIndex) {
				changed(surface.actorIndex);
				changed(pose.actorIndex);
				surface.actorIndex = pose.actorIndex;
			}
		}
		for (auto& surface : std::span(surfaces).first(surfaceCapacity.load())) {
			if (surface.geometry && !surface.seen) {
				changed(surface.actorIndex);
				surfaceSlots.erase(surface.geometry.get());

				if (surface.mesh < meshes.size())
					meshReleased |= --meshes[surface.mesh].references == 0;
				const auto generation = surface.generation;
				surface = {};
				surface.generation = generation;
			}
		}
		rejected = 0;
		GrowSurfaces();
		for (auto& pose : poses) {
			if (pose.slot < kSurfaces)
				continue;
			auto found = std::ranges::find_if(surfaces, [&](const Surface& s) { return s.geometry == pose.geometry && s.actor == pose.actor && s.root == pose.root && s.skin == pose.skin && s.skinPartition == pose.skinPartition; });
			if (found == surfaces.end())
				found = std::find_if(surfaces.begin(), surfaces.begin() + surfaceCapacity.load(), [](const Surface& s) { return !s.geometry; });
			if (found == surfaces.begin() + surfaceCapacity.load())
				found = surfaces.end();
			if (found == surfaces.end()) {
				++rejected;
				continue;
			}
			const auto slot = static_cast<unsigned>(found - surfaces.begin());
			if (!found->geometry) {
				ClearSurface(slot);
				if (++found->generation == 0)
					++found->generation;
				found->mesh = AcquireMesh(pose);
				if (found->mesh == Core::kInvalidRoute) {
					++rejected;
					continue;
				}
				found->geometry = pose.geometry;
				surfaceSlots.emplace(pose.geometry.get(), slot);
				found->root = pose.root;
				found->skin = pose.skin;
				found->skinPartition = pose.skinPartition;
				found->reference = pose.reference;
				found->actor = pose.actor;
				found->actorIndex = pose.actorIndex;
				found->bareSkin = pose.bareSkin;
				found->decayOrigin = decayTime;
				found->seen = true;
				changed(pose.actorIndex);
			}
			pose.slot = slot;
		}
		if (changedActors) {
			++lookupReconciles;
			ReconcileLookups(changedActors);
		}
		if (meshReleased)
			for (auto& mesh : meshes)
				if (!mesh.references) {
					meshWorkPending |= !mesh.draws.empty();
					mesh = {};
				}
	}

	void ActorCoatings::SetChannelProvider(CoatingChannel channel, ICoatingChannelProvider* provider) noexcept
	{
		channelProviders[std::to_underlying(channel)] = provider;
	}

	CoatingChannelState ActorCoatings::ChannelState(CoatingChannel channel) const noexcept
	{
		const auto* provider = channelProviders[std::to_underlying(channel)];
		return provider ? provider->CoatingState() : CoatingChannelState{};
	}

	void ActorCoatings::BeginFrame(float deltaTime, bool frameRequired)
	{
		const auto bloodState = ChannelState(CoatingChannel::kBlood);
		const auto snowState = ChannelState(CoatingChannel::kSnow);
		const bool blood = bloodState.enabled;
		const bool snow = snowState.enabled;
		captureRequired = frameRequired || requested.load() || dumpRequested.load();
		required.store(captureRequired || (occupied > 0 && (blood || snow)));
		if (setupFailed || (!Needed() && occupied == 0))
			return;
		try {
			SetupCoatings();
		} catch (const std::exception& error) {
			setupFailed = true;
			logger::error("[SSPP] Actor coatings disabled, resource setup failed: {}", error.what());
			return;
		}
		if (!IsReady())
			return;
		if (!poses.empty() && occupied == 0)
			Reconcile();
		if (clearRequested.exchange(false))
			for (unsigned slot = 0; slot < surfaceCapacity.load(); ++slot)
				if (surfaces[slot].geometry)
					ClearSurface(slot);
		coatingParameters.delta = std::clamp(deltaTime, 0.0F, 0.1F);
		resolveDelta += coatingParameters.delta;
		coatingParameters.time += coatingParameters.delta;
		coatingParameters.bloodLifetime = bloodState.lifetime;
		coatingParameters.snowLifetime = snowState.lifetime;
		if (coatingParameters.bloodLifetime > 0)
			decayTime[kBloodClock] += coatingParameters.delta * kDecayPerLifetime / coatingParameters.bloodLifetime;
		if (coatingParameters.snowLifetime > 0)
			decayTime[kSnowClock] += coatingParameters.delta * kDecayPerLifetime / coatingParameters.snowLifetime;
		skinSnowMelt = MeltOnSkin(snowState.lifetime, snowState.skinMeltwaterDuration);
		if (skinSnowMelt.lifetime > 0)
			decayTime[kSkinSnowClock] += coatingParameters.delta * kDecayPerLifetime / skinSnowMelt.lifetime;
		frameConstants.brushSettings = float4{ snowState.depositScale, 32, 0, 0 };
		coatingParameters.padding = (coatingParameters.blood != 0) != blood || (coatingParameters.snow != 0) != snow ? 1.0F : 0.0F;
		coatingParameters.blood = blood;
		coatingParameters.snow = snow;
		coatingParameters.route = eventRoute.index;
		UpdateSurfaces();
		coatingCB->Update(coatingParameters);
		if (!blood && !snow && !frameRequired && !requested.load())
			Reset();
	}

	void ActorCoatings::Resolve(bool force)
	{
		if (!IsReady())
			return;
		if (occupied && (resolveDelta >= 1.0F / 30 || coatingParameters.padding != 0 || force)) {
			if (PaintChanging())
				AgeCoatings(resolveDelta);
			resolveDelta = 0;
			coatingParameters.padding = 0;
			for (unsigned i = 0; i < surfaceSpan; ++i)
				if (rebase[i]) {
					surfaces[i].decayOrigin = decayTime;
					decayScales[i] = float2{ 1, 1 };
				}
		}
	}

	void ActorCoatings::AgeCoatings(float deltaTime)
	{
		if (deltaTime <= 0 && !captureRequired && coatingParameters.blood && coatingParameters.snow)
			return;
		CS_GPU_PASS("SSPP::CoatingAgeAndResolve");
		UploadSurfaces();
		depositsPending = false;
		coatingParameters.delta = deltaTime;
		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* nullMaterial[kMaterialViewCount]{};
		context->PSSetShaderResources(kMaterialViewSlot, kMaterialViewCount, nullMaterial);
		coatingParameters.waterField = float4{};
		if (std::ranges::any_of(poses, [](const Pose& p) { return p.waterHeight > kMinimumWaterHeight; }))
			for (auto* provider : channelProviders)
				if (provider && provider->BindCoatingWashWater(coatingParameters.waterField))
					break;
		coatingCB->Update(coatingParameters);
		auto* cb = coatingCB->CB();
		context->CSSetConstantBuffers(4, 1, &cb);
		ID3D11ShaderResourceView* views[]{ surfaceBuffer->srv.get(), attachmentSRV.get() };
		context->CSSetShaderResources(1, 2, views);
		ID3D11UnorderedAccessView* outputs[]{ coatingUAV.get(), activity->uav.get(), deposits->uav.get() };
		context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
		auto* volumes = ActorCollisionProvider::GetSingleton().SRV();
		context->CSSetShaderResources(6, 1, &volumes);
		context->CSSetShader(ageCS.get(), nullptr, 0);
		context->Dispatch(kResolution / 32, kResolution / 32, surfaceSpan);
		ID3D11UnorderedAccessView* clear[6]{};
		context->CSSetUnorderedAccessViews(0, 6, clear, nullptr);
		ID3D11ShaderResourceView* nullVolume{};
		context->CSSetShaderResources(6, 1, &nullVolume);
		ID3D11ShaderResourceView* nullViews[2]{};
		context->CSSetShaderResources(1, 2, nullViews);
	}

	void ActorCoatings::Consume(const Core::GPUEventConsumerContext& input)
	{
		auto& actors = ActorCollisionProvider::GetSingleton();
		if (!IsReady() || poses.empty() || !input.events || !input.counters || !actors.Count())
			return;
		auto* context = globals::d3d::context;
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		CS_GPU_PASS("SSPP::CoatingLookupPaint");
		UploadSurfaces();
		depositsPending = true;
		constants->Update(frameConstants);
		auto* cb = constants->CB();
		context->CSSetConstantBuffers(0, 1, &cb);
		cb = coatingCB->CB();
		context->CSSetConstantBuffers(4, 1, &cb);
		context->CSSetConstantBuffers(3, 1, &input.lifecycleConstants);
		ID3D11ShaderResourceView* views[]{ lookupSRV.get(), nullptr, input.events, surfaceBuffer->srv.get(), ChannelState(CoatingChannel::kBlood).pigment, nullptr, actors.SRV(), snowGrainSRV.get() };
		context->CSSetShaderResources(0, 8, views);
		ID3D11ShaderResourceView* bindings[]{ LookupBindingsSRV(), MeshBindingsSRV() };
		context->CSSetShaderResources(18, 2, bindings);
		const UINT zero[4]{};
		context->ClearUnorderedAccessViewUint(counts->uav.get(), zero);
		ID3D11UnorderedAccessView* outputs[]{ deposits->uav.get(), activity->uav.get(), attachmentUAV.get(), counts->uav.get(), lastProduced->uav.get(), nullptr, nullptr, input.counters };
		context->CSSetUnorderedAccessViews(0, 8, outputs, nullptr);
		auto* sample = sampler.get();
		context->CSSetSamplers(0, 1, &sample);
		context->CSSetShader(mapCS.get(), nullptr, 0);
		context->Dispatch(kBrushes, 1, 1);
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		ID3D11ShaderResourceView* nullViews[8]{};
		context->CSSetShaderResources(0, 8, nullViews);
		context->CSSetShaderResources(18, 2, nullViews);
	}

	void ActorCoatings::WriteDrawData(const MaterialParameters& material, const std::array<UINT, 4>& coordinates)
	{
		auto& perDraw = globals::state->permutationData.PerDrawFeatureData;
		std::memcpy(&perDraw[kDrawDataSlot], &material, sizeof(material));
		std::memcpy(&perDraw[kDrawDataSlot + kMaterialDrawDataCount], coordinates.data(), sizeof(coordinates));
	}

	bool ActorCoatings::BeginDraw(RE::BSGeometry* geometry)
	{
		const auto found = surfaceSlots.empty() ? surfaceSlots.end() : surfaceSlots.find(geometry);
		if (!coatingSRV || found == surfaceSlots.end()) {
			drawGeometry = nullptr;
			if (std::exchange(drawDataEnabled, false))
				WriteDrawData({}, {});
			return false;
		}
		drawGeometry = geometry;
		BindMaterial(found->second);
		return true;
	}

	void ActorCoatings::BindMaterial(std::uint32_t slot)
	{
		MaterialParameters parameters{};
		if (globals::features::screenSpacePhysicalParticles.IsEnabled() && IsReady())
			parameters.slot = slot;
		const auto bloodState = ChannelState(CoatingChannel::kBlood);
		const auto snowState = ChannelState(CoatingChannel::kSnow);
		parameters.blood = bloodState.enabled;
		parameters.snow = snowState.enabled;
		parameters.roughness = snowState.roughness;
		parameters.snowBrightness = snowState.brightness;
		const bool coated = parameters.slot != Core::kInvalidRoute;
		if (coated) {
			parameters.bloodScale = decayScales[parameters.slot].x;
			parameters.snowScale = decayScales[parameters.slot].y;
			const auto size = meshes[surfaces[parameters.slot].mesh].unitsPerUV;
			const float worldScale = std::abs(drawGeometry->world.scale);
			parameters.grainScale = float4{ size.x * worldScale / 32, size.y * worldScale / 32, snowState.enabled && surfaces[parameters.slot].bareSkin ? skinSnowMelt.meltwaterExponent : 0, 0 };
		}
		drawMaterial = parameters;
		drawDataEnabled = false;
		WriteDrawData(parameters, {});
		if (!coated)
			return;
		ID3D11ShaderResourceView* views[kMaterialViewCount]{ snowGrainSRV.get(), coatingSRV.get(), bloodState.pigment };
		globals::d3d::context->PSSetShaderResources(kMaterialViewSlot, kMaterialViewCount, views);
	}

	double ActorCoatings::EstimatedVRAMMiB(std::uint32_t actors, std::uint32_t colliding) noexcept
	{
		std::uint32_t capacity = colliding ? 1 : 0;
		while (capacity < std::min(colliding, std::uint32_t(SSPP_ACTOR_COLLISION_ACTORS))) capacity *= 2;
		constexpr double auxiliary = sizeof(ActorCollisionProvider::ActorGPU) * SSPP_ACTOR_COLLISION_ACTORS +
		                             sizeof(SurfaceGPU) * kSurfaces + 4 * (kSurfaces * kActivityTilesPerSurface + kLookups + SSPP_ACTOR_COLLISION_ACTORS * kSurfaces + kBrushes) +
		                             174762 + 20 + sizeof(Constants) + sizeof(CoatingParameters) + sizeof(MaterialParameters) + 16 +
		                             SSPP_LOOKUP_WIDTH * SSPP_LOOKUP_HEIGHT * 2;
		return (std::min(actors * kSurfacesPerActor, kSurfaces) * kResolution * kResolution * 20.0 + auxiliary) / (1024 * 1024) +
		       capacity * SSPP_ACTOR_CAPSULES * SSPP_LOOKUP_WIDTH * SSPP_LOOKUP_HEIGHT * 4.0 / (1024 * 1024);
	}

	double ActorCoatings::SharedUVEstimateMiB(std::uint32_t actors) const noexcept
	{
		const auto bytes = generatedUVBytes.load();
		const auto residentCount = paintedActorCount.load();
		return bytes && residentCount ? double(bytes) / (1024 * 1024) * actors / residentCount : actors * (100000.0 * 32 / (1024 * 1024));
	}

	double ActorCoatings::AllocatedVRAMMiB() const noexcept
	{
		return surfaceCapacity ? EstimatedVRAMMiB(surfaceCapacity.load() / kSurfacesPerActor, 0) + lookupCapacity.load() * .03125 + generatedUVBytes.load() / (1024.0 * 1024.0) : 0;
	}

	nlohmann::json ActorCoatings::Inspect() const
	{
		nlohmann::json readiness{ { "coatingTarget", bool(coatingRTV) }, { "ageShader", bool(ageCS) }, { "paintShader", bool(mapCS) },
			{ "referenceShader", bool(referenceVS) }, { "lookupShaders", lookupGS && lookupPS }, { "lookupTarget", bool(lookupSRV) },
			{ "captureRequired", captureRequired.load() }, { "lookupReconciles", lookupReconciles.load() }, { "drawRangeDiscoveries", drawRangeDiscoveries.load() }, { "required", required.load() }, { "poses", poses.size() } };
		auto residentList = nlohmann::json::array();
		for (const auto& entry : residentDiagnostics) {
			const auto value = entry.load();
			if (!value)
				continue;
			const auto collision = static_cast<std::uint32_t>(value >> 32);
			residentList.push_back({ { "formID", std::format("{:08X}", static_cast<std::uint32_t>(value)) }, { "capsuleSlot", collision == Core::kInvalidRoute ? -1 : static_cast<int>(collision) } });
		}
		readiness["residents"] = std::move(residentList);
		return { { "readiness", std::move(readiness) }, { "mode", "capsule-surface-generated-uv" }, { "generatedUVMiB", generatedUVBytes.load() / (1024.0 * 1024.0) }, { "lookupBuilds", lookupBuilds.load() }, { "brushCapacity", kBrushes }, { "samplesPerBrush", 64 }, { "lookupCapsuleCapacity", lookupCapacity.load() }, { "lookupMiB", lookupCapacity.load() * .03125 }, { "scratchDepthKiB", 16 }, { "sharedMeshes", sharedMeshes.load() }, { "sharedCapsuleLookups", sharedLookups.load() }, { "allocatedMiB", AllocatedVRAMMiB() }, { "maximumActors", SSPP_RESIDENT_ACTORS }, { "residentActors", residentActorCount.load() }, { "surfaceCapacity", surfaceCapacity.load() }, { "surfaces", published[0].load() }, { "rejected", published[1].load() }, { "draws", published[2].load() }, { "paintReady", published[3].load() != 0 }, { "coatingMiB", surfaceCapacity.load() * .125 }, { "frame", published[4].load() } };
	}
}
