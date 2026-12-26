#include "../OrthographicHeightField.h"
#include "../Utils/WaterRipples.h"
#include "Features/UnifiedWater.h"
#include "Globals.h"
#include "GpuPass.h"
#include "PhysicalSnow.h"
#include "State.h"
#include "Utils/D3D.h"

namespace
{
	constexpr std::uint32_t kIndirectArgumentCount = 8U;
	constexpr std::uint32_t kInitialIndirectArgs[kIndirectArgumentCount]{ 4U, 0U, 0U, 0U, 0U, 1U, 1U, 0U };
	constexpr std::uint32_t kStoragePageRecords = 4096U;
	constexpr double kSettledRecordHeadroomSeconds = 0.5;
	constexpr double kMinimumSettledRecords = 256.0;
	constexpr float kSolidUpdateIntervalSeconds = 0.25F;
	constexpr float kMaximumUpdateDeltaSeconds = 0.25F;

	struct SnowRecord
	{
		float4 positionBirth, normalLifetime, appearance;
	};
	static_assert(sizeof(SnowRecord) == 48);

	std::unique_ptr<Buffer> MakeSnowBuffer(std::uint32_t a_count, bool a_arguments, const char* a_name)
	{
		auto desc = StructuredBufferDesc<SnowRecord>(a_count, true, false);
		D3D11_SUBRESOURCE_DATA data{ kInitialIndirectArgs, 0, 0 };
		if (a_arguments) {
			desc.ByteWidth = sizeof(kInitialIndirectArgs);
			desc.StructureByteStride = 0;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		}
		auto result = std::make_unique<Buffer>(desc, a_arguments ? &data : nullptr, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = a_arguments ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		srv.BufferEx.NumElements = a_arguments ? kIndirectArgumentCount : a_count;
		srv.BufferEx.Flags = a_arguments ? D3D11_BUFFEREX_SRV_FLAG_RAW : 0;
		result->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = srv.Format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = srv.BufferEx.NumElements;
		uav.Buffer.Flags = a_arguments ? D3D11_BUFFER_UAV_FLAG_RAW : 0;
		result->CreateUAV(uav);
		return result;
	}

	void UnbindSnowCompute(ID3D11DeviceContext* a_context)
	{
		ID3D11ShaderResourceView* srvs[7]{};
		ID3D11UnorderedAccessView* uavs[8]{};
		a_context->CSSetShaderResources(0, 7, srvs);
		a_context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
	}
}

bool PhysicalSnow::TerminalStorage::EnsureResources()
{
	std::array<std::uint32_t, 2> requested{};
	const float lifetimes[]{ owner.activeSettings.solidFadeLifetime, owner.activeSettings.meltLifetime };
	for (unsigned kind = 0; kind < requested.size(); ++kind) {
		const double demand = owner.settings.maximumParticles + std::ceil(double(owner.SnowfallRate()) * (lifetimes[kind] + kSettledRecordHeadroomSeconds)) + kMinimumSettledRecords;
		const auto required = static_cast<std::uint32_t>(std::min(demand, double(owner.settings.maximumSettledParticles)));
		requested[kind] = (required + kStoragePageRecords - 1U) & ~(kStoragePageRecords - 1U);
	}
	if (allocationFailed && requested == failedRequest)
		return false;
	try {
		if (!constants)
			constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Constants>(), "PhysicalSnow::TerminalCB");
		if (!waterInputs)
			waterInputs = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ScreenSpacePhysicalParticles::Core::RestingInputs>(), "PhysicalSnow::WaterCB");
		if (!workArgs)
			workArgs = MakeSnowBuffer(kIndirectArgumentCount, true, "PhysicalSnow::WorkArgs");
		if (!rippleSampler) {
			D3D11_SAMPLER_DESC sampler{};
			sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
			sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sampler.MaxLOD = D3D11_FLOAT32_MAX;
			winrt::check_hresult(globals::d3d::device->CreateSamplerState(&sampler, rippleSampler.put()));
			Util::SetResourceName(rippleSampler.get(), "PhysicalSnow::RippleSampler");
		}
		for (std::uint32_t kind = 0; kind < 2; ++kind) {
			auto& pool = pools[kind];
			if (requested[kind] <= pool.capacity && pool.capacity <= owner.settings.maximumSettledParticles)
				continue;
			const auto capacity = requested[kind];
			Pool replacement;
			for (auto i = 0; i < 2; ++i) {
				replacement.data[i] = MakeSnowBuffer(capacity, false, kind ? "PhysicalSnow::WaterData" : "PhysicalSnow::SolidData");
				replacement.args[i] = MakeSnowBuffer(kIndirectArgumentCount, true, kind ? "PhysicalSnow::WaterArgs" : "PhysicalSnow::SolidArgs");
			}
			if (pool.capacity && capacity > pool.capacity) {
				D3D11_BOX box{ 0, 0, 0, pool.data[pool.front]->desc.ByteWidth, 1, 1 };
				globals::d3d::context->CopySubresourceRegion(replacement.data[0]->resource.get(), 0, 0, 0, 0,
					pool.data[pool.front]->resource.get(), 0, &box);
				globals::d3d::context->CopyResource(replacement.args[0]->resource.get(), pool.args[pool.front]->resource.get());
			}
			replacement.capacity = capacity;
			pool = std::move(replacement);
			logger::info("[PhysicalSnow] {} storage resized to {} records ({} MiB, both buffers)",
				kind ? "Water" : "Solid", capacity, capacity * sizeof(SnowRecord) * 2.0 / 1048576.0);
		}
		allocationFailed = false;
		return IsReady();
	} catch (const std::exception& error) {
		if (!allocationFailed)
			logger::error("[PhysicalSnow] Terminal allocation failed; stopping new snowfall: {}", error.what());
		allocationFailed = true;
		failedRequest = requested;
		return false;
	}
}

bool PhysicalSnow::TerminalStorage::IsReady() const noexcept
{
	return constants && waterInputs && rippleSampler && workArgs && prepareCS && updateCS && transferCS && pools[0].capacity && pools[1].capacity;
}

void PhysicalSnow::TerminalStorage::QueueShaders(Util::AsyncShaderSet& a_set)
{
	a_set.Add<ID3D11ComputeShader>(prepareCS, L"Data\\Shaders\\PhysicalSnow\\PhysicalSnowTerminalCS.hlsl", {}, "PrepareMain");
	a_set.Add<ID3D11ComputeShader>(updateCS, L"Data\\Shaders\\PhysicalSnow\\PhysicalSnowTerminalCS.hlsl", {}, "UpdateMain");
	a_set.Add<ID3D11ComputeShader>(transferCS, L"Data\\Shaders\\PhysicalSnow\\PhysicalSnowTerminalCS.hlsl", {}, "TransferMain");
}

void PhysicalSnow::TerminalStorage::ClearShaders()
{
	prepareCS = nullptr;
	updateCS = nullptr;
	transferCS = nullptr;
	allocationFailed = false;
}

void PhysicalSnow::TerminalStorage::Reset()
{
	allocationFailed = false;
	const UINT clear[4]{};
	for (auto& pool : pools)
		for (auto& args : pool.args)
			if (args)
				globals::d3d::context->ClearUnorderedAccessViewUint(args->uav.get(), clear);
	lastUpdate = lastSolidUpdate = globals::state->timer;
	solidLifetime.Reset();
	waterLifetime.Reset();
}

float PhysicalSnow::TerminalStorage::MemoryMiB() const noexcept
{
	return (pools[0].capacity + pools[1].capacity) * (2.0F * sizeof(SnowRecord) / 1048576.0F);
}

PhysicalSnow::TerminalStorage::PoolBinding PhysicalSnow::TerminalStorage::CurrentPool(std::uint32_t a_kind) const noexcept
{
	if (a_kind >= std::size(pools))
		return {};
	const auto& pool = pools[a_kind];
	if (!pool.capacity)
		return {};
	return { pool.data[pool.front]->srv.get(), pool.args[pool.front]->srv.get(), pool.capacity };
}

float PhysicalSnow::TerminalStorage::LingerSeconds() const noexcept
{
	return owner.settings.enabled ?
	           std::max(solidLifetime.Seconds(), waterLifetime.Seconds()) + kSolidUpdateIntervalSeconds :
	           0.0F;
}

void PhysicalSnow::TerminalStorage::Consume(const ScreenSpacePhysicalParticles::Core::GPUEventConsumerContext& a_context)
{
	if (!IsReady())
		return;
	auto* context = globals::d3d::context;
	const float now = globals::state->timer;
	Constants cb{ now, std::clamp(now - lastUpdate, 0.0F, kMaximumUpdateDeltaSeconds), 0, 0,
		owner.activeSettings.solidFadeLifetime, owner.activeSettings.meltLifetime, pools[0].capacity, pools[1].capacity };
	lastUpdate = now;
	solidLifetime.Record(now, cb.solidLifetime);
	waterLifetime.Record(now, cb.waterLifetime);
	const auto ripples = ScreenSpacePhysicalParticles::GetWaterRipples();
	cb.rippleMapping = ripples.mapping;
	ScreenSpacePhysicalParticles::Core::RestingInputs water{};
	auto& height = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
	// Flakes melting on water follow its captured surface after the last airborne one lands.
	if (ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().EmptySeconds() <= waterLifetime.Seconds())
		height.RequestCapture();
	water.waterAvailable = height.WaterReady();
	water.waterMapping = float4{ height.WaterCenter().x, height.WaterCenter().y, height.WaterHalfExtent(), height.WaterTexelSize() };
	water.flowSpeed = owner.activeSettings.waterFlowSpeed;
	if (globals::features::unifiedWater.loaded)
		globals::features::unifiedWater.GetFlowmapMapping(water.flowMapping.x, water.flowMapping.y, water.flowMapping.z, water.flowMapping.w);
	waterInputs->Update(water);
	ID3D11Buffer* waterCB = waterInputs->CB();
	context->CSSetConstantBuffers(4, 1, &waterCB);
	for (std::uint32_t kind = 0; kind < 2; ++kind) {
		{
			CS_GPU_PASS_SELECT(kind, "PhysicalSnow::WaterMelt", "PhysicalSnow::SolidReclaim");
			if (kind || now - lastSolidUpdate >= kSolidUpdateIntervalSeconds) {
				auto& pool = pools[kind];
				const auto back = 1U - pool.front;
				cb.water = kind;
				cb.capacity = pool.capacity;
				constants->Update(cb);
				ID3D11Buffer* constant = constants->CB();
				context->CSSetConstantBuffers(7, 1, &constant);
				ID3D11ShaderResourceView* inputs[]{ pool.data[pool.front]->srv.get(), pool.args[pool.front]->srv.get() };
				context->CSSetShaderResources(0, 2, inputs);
				ID3D11UnorderedAccessView* outputs[]{ pool.data[back]->uav.get(), pool.args[back]->uav.get(), workArgs->uav.get() };
				context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
				context->CSSetShader(prepareCS.get(), nullptr, 0);
				context->Dispatch(1, 1, 1);
				ID3D11UnorderedAccessView* nullView{};
				context->CSSetUnorderedAccessViews(2, 1, &nullView, nullptr);
				ID3D11ShaderResourceView* flowmap = globals::features::unifiedWater.loaded ? globals::features::unifiedWater.GetFlowmapSRV() : nullptr;
				ID3D11ShaderResourceView* waterViews[]{ height.WaterSRV(), flowmap, ripples.view };
				context->CSSetShaderResources(4, 3, waterViews);
				auto* sampler = rippleSampler.get();
				context->CSSetSamplers(1, 1, &sampler);
				context->CSSetShader(updateCS.get(), nullptr, 0);
				context->DispatchIndirect(workArgs->resource.get(), 0);
				UnbindSnowCompute(context);
				pool.front = back;
				if (!kind)
					lastSolidUpdate = now;
			}
		}
	}
	constants->Update(cb);
	ID3D11Buffer* constant = constants->CB();
	context->CSSetConstantBuffers(7, 1, &constant);
	context->CSSetConstantBuffers(3, 1, &a_context.lifecycleConstants);
	context->CSSetShaderResources(0, 1, &a_context.events);
	ID3D11UnorderedAccessView* outputs[8]{ pools[0].data[pools[0].front]->uav.get(), pools[0].args[pools[0].front]->uav.get(),
		pools[1].data[pools[1].front]->uav.get(), pools[1].args[pools[1].front]->uav.get(), nullptr, nullptr, nullptr, a_context.counters };
	context->CSSetUnorderedAccessViews(0, 8, outputs, nullptr);
	context->CSSetShader(transferCS.get(), nullptr, 0);
	{
		CS_GPU_PASS("PhysicalSnow::TerminalTransfer");
		context->DispatchIndirect(a_context.dispatchArguments, a_context.dispatchArgumentOffset);
	}
	UnbindSnowCompute(context);
}

void PhysicalSnow::TerminalStorage::Draw(ID3D11DeviceContext* a_context, std::uint32_t a_kind)
{
	const auto& pool = pools[a_kind];
	if (!pool.capacity)
		return;
	ID3D11ShaderResourceView* data = pool.data[pool.front]->srv.get();
	a_context->VSSetShaderResources(0, 1, &data);
	a_context->DrawInstancedIndirect(pool.args[pool.front]->resource.get(), 0);
	data = nullptr;
	a_context->VSSetShaderResources(0, 1, &data);
}
