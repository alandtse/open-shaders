#include "ParticlePointLights.h"
#include "Deferred.h"
#include "Features/LightLimitFix.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"

#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/D3D.h"

#if defined(ENABLE_EFFECTS11)
#	include "Features/Effects11.h"
#endif

#include <vector>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr std::uint32_t kSettledPoolCount = 2U;
		constexpr std::uint32_t kDispatchArgumentCount = 3U;
		constexpr const wchar_t* kShaderPath = L"Data\\Shaders\\ScreenSpacePhysicalParticles\\ParticlePointLightCS.hlsl";
	}

	ParticlePointLights& ParticlePointLights::GetSingleton() noexcept
	{
		static ParticlePointLights singleton;
		return singleton;
	}

	ParticlePointLights::ParticlePointLights() = default;
	ParticlePointLights::~ParticlePointLights() = default;

	bool ParticlePointLights::Active() const noexcept
	{
		if (!globals::features::lightLimitFix.loaded)
			return false;
		const auto views = ClusteredLighting::GetActiveClusterViews();
		return views[0] && views[1] && views[2];
	}

	void ParticlePointLights::ClearShaderCache()
	{
		visibleCS = nullptr;
		settledCS = nullptr;
		settledArgumentsCS = nullptr;
		compileFailed = false;
		visibleValid = false;
		settledValid = {};
	}

	void ParticlePointLights::Reset()
	{
		parameters.reset();
		visibleLight.reset();
		settledLights = {};
		settledArguments.reset();
	}

	bool ParticlePointLights::EnsureShaders()
	{
		if (compileFailed)
			return false;
		if (!parameters)
			parameters = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Parameters>(), "SSPP::PointLightParams");
		if (!settledArguments)
			settledArguments = Util::CreateRawBuffer(kDispatchArgumentCount * sizeof(std::uint32_t), D3D11_BIND_UNORDERED_ACCESS,
				D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::SettledPointLightArgs");

		std::vector<std::pair<const char*, const char*>> defines;
		if (globals::features::lightLimitFix.loaded)
			defines.emplace_back("LIGHT_LIMIT_FIX", "");
#if defined(ENABLE_EFFECTS11)
		if (globals::features::effects11.loaded)
			defines.emplace_back("EFFECTS11", "");
#endif
		const auto compile = [&defines](auto& a_shader, const char* a_entry) {
			if (!a_shader)
				a_shader.attach(static_cast<ID3D11ComputeShader*>(
					Util::CompileShader(kShaderPath, defines, "cs_5_0", a_entry)));
		};
		compile(visibleCS, "VisibleMain");
		compile(settledArgumentsCS, "SettledDispatchMain");
		compile(settledCS, "SettledMain");
		compileFailed = !visibleCS || !settledCS || !settledArgumentsCS;
		return !compileFailed && parameters && settledArguments;
	}

	bool ParticlePointLights::EnsureLight(std::unique_ptr<Buffer>& a_light, std::uint32_t a_capacity, const char* a_name)
	{
		if (!a_capacity)
			return false;
		if (!a_light || a_light->desc.ByteWidth != a_capacity * sizeof(float4))
			a_light = Util::CreateStructuredBuffer<float4>(a_capacity, a_name);
		return true;
	}

	void ParticlePointLights::BindSharedState(ID3D11DeviceContext* a_context, ID3D11Buffer* a_frameConstants, ID3D11Buffer* a_gamePerFrameConstants)
	{
		ID3D11Buffer* parameterBuffer = parameters->CB();
		a_context->CSSetConstantBuffers(4, 1, &parameterBuffer);
		if (a_frameConstants)
			a_context->CSSetConstantBuffers(0, 1, &a_frameConstants);
		if (a_gamePerFrameConstants)
			a_context->CSSetConstantBuffers(12, 1, &a_gamePerFrameConstants);
		const auto clusters = ClusteredLighting::GetActiveClusterViews();
		a_context->CSSetShaderResources(35, static_cast<UINT>(clusters.size()), clusters.data());
		ID3D11SamplerState* sampler = globals::deferred->linearSampler;
		a_context->CSSetSamplers(0, 1, &sampler);
		if (!globals::state)
			return;
		ID3D11Buffer* shared = globals::state->sharedDataCB ? globals::state->sharedDataCB->CB() : nullptr;
		ID3D11Buffer* features = globals::state->featureDataCB ? globals::state->featureDataCB->CB() : nullptr;
		a_context->CSSetConstantBuffers(5, 1, &shared);
		a_context->CSSetConstantBuffers(6, 1, &features);
	}

	void ParticlePointLights::Unbind(ID3D11DeviceContext* a_context, bool a_shadowsBound) const
	{
		ID3D11ShaderResourceView* nullSRVs[5]{};
		a_context->CSSetShaderResources(0, 5, nullSRVs);
		a_context->CSSetShaderResources(35, 3, nullSRVs);
		ID3D11UnorderedAccessView* nullUAVs[2]{};
		a_context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
		ID3D11SamplerState* nullSampler{};
		a_context->CSSetSamplers(0, 1, &nullSampler);
		a_context->CSSetShader(nullptr, nullptr, 0);
		if (a_shadowsBound)
			globals::features::lightLimitFix.UnbindShadowResourcesCS();
	}

	ID3D11ShaderResourceView* ParticlePointLights::DispatchVisible(const Core::ParticleRenderContext& a_context, bool a_nativeEffect)
	{
		visibleValid = false;
		if (!Active() || !a_context.context || !a_context.visibleParticleIDs || !a_context.counters || !a_context.positionAge)
			return nullptr;
		if (!EnsureShaders() || !EnsureLight(visibleLight, a_context.particleCapacity, "SSPP::VisiblePointLights"))
			return nullptr;

		auto* context = a_context.context;
		const bool shadowsBound = globals::features::lightLimitFix.BindShadowResourcesCS();
		parameters->Update(Parameters{ a_context.visibleSegmentBase, a_context.particleCapacity, a_context.renderClass,
			a_nativeEffect ? 1U : 0U, shadowsBound ? 1U : 0U });
		BindSharedState(context, a_context.frameConstants, a_context.gamePerFrameConstants);

		ID3D11ShaderResourceView* inputs[]{ a_context.visibleParticleIDs, a_context.counters, a_context.positionAge };
		context->CSSetShaderResources(0, 3, inputs);
		ID3D11UnorderedAccessView* output = visibleLight->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(visibleCS.get(), nullptr, 0);
		{
			CS_GPU_PASS_SELECT(a_nativeEffect, "SSPP::NativePointLights", "SSPP::SnowPointLights");
			a_context.DispatchPreparation();
		}
		Unbind(context, shadowsBound);
		visibleValid = true;
		return VisibleSRV();
	}

	ID3D11ShaderResourceView* ParticlePointLights::DispatchSettled(const Core::ParticleRenderContext& a_context,
		ID3D11ShaderResourceView* a_records, ID3D11ShaderResourceView* a_arguments,
		std::uint32_t a_capacity, std::uint32_t a_kind)
	{
		if (a_kind >= kSettledPoolCount)
			return nullptr;
		settledValid[a_kind] = false;
		if (!Active() || !a_context.context || !a_records || !a_arguments)
			return nullptr;
		if (!EnsureShaders() ||
			!EnsureLight(settledLights[a_kind], a_capacity, a_kind ? "SSPP::WaterSettledPointLights" : "SSPP::SolidSettledPointLights"))
			return nullptr;

		auto* context = a_context.context;
		const bool shadowsBound = globals::features::lightLimitFix.BindShadowResourcesCS();
		parameters->Update(Parameters{ 0U, a_capacity, 0U, 0U, shadowsBound ? 1U : 0U });
		BindSharedState(context, a_context.frameConstants, a_context.gamePerFrameConstants);

		ID3D11ShaderResourceView* arguments = a_arguments;
		context->CSSetShaderResources(4, 1, &arguments);
		ID3D11UnorderedAccessView* dispatchArgs = settledArguments->uav.get();
		context->CSSetUnorderedAccessViews(1, 1, &dispatchArgs, nullptr);
		context->CSSetShader(settledArgumentsCS.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		ID3D11UnorderedAccessView* nullUAV{};
		context->CSSetUnorderedAccessViews(1, 1, &nullUAV, nullptr);

		ID3D11ShaderResourceView* records = a_records;
		context->CSSetShaderResources(3, 1, &records);
		ID3D11UnorderedAccessView* output = settledLights[a_kind]->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(settledCS.get(), nullptr, 0);
		{
			CS_GPU_PASS_SELECT(a_kind == 0U, "PhysicalSnow::SolidPointLights", "PhysicalSnow::WaterPointLights");
			context->DispatchIndirect(settledArguments->resource.get(), 0);
		}
		Unbind(context, shadowsBound);
		settledValid[a_kind] = true;
		return SettledSRV(a_kind);
	}
}
