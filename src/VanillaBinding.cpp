#include "VanillaBinding.h"

#include "Deferred.h"
#include "EngineFixes/WaterReflectionCubemapFix.h"
#include "Features/CloudShadows.h"
#include "Features/LODShadows.h"
#include "Features/PhysicalSky.h"
#include "Features/Skylighting.h"
#include "Features/TerrainShadows.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

namespace VanillaBinding
{
	void BindSharedConstantBuffers(SharedBuffers a_buffers)
	{
		auto* state = globals::state;
		auto* context = globals::d3d::context;
		ID3D11Buffer* buffers[] = { state->permutationCB->CB(), state->sharedDataCB->CB(), state->featureDataCB->CB() };
		if (a_buffers == SharedBuffers::All)
			context->PSSetConstantBuffers(4, static_cast<UINT>(std::size(buffers)), buffers);
		else
			context->PSSetConstantBuffers(5, 2, buffers + 1);
		state->BindSharedDataCS(context);
	}

	void BindSceneDepth()
	{
		auto* srv = Util::GetCurrentSceneDepthSRV(true);
		globals::d3d::context->PSSetShaderResources(17, 1, &srv);
	}

	void BindSkyResources(const RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->shaderProperty)
			return;

		auto* state = globals::state;
		auto* context = globals::d3d::context;
		// The Sky vertex shader uses the per-draw Sun, Moon and Secunda flags for billboard sizing.
		auto* permutationBuffer = state->permutationCB->CB();
		context->VSSetConstantBuffers(4, 1, &permutationBuffer);

		const auto* skyProperty = static_cast<const RE::BSSkyShaderProperty*>(a_pass->shaderProperty);
		if (skyProperty->uiSkyObjectType != RE::BSSkyShaderProperty::SkyObject::SO_SUN_GLARE)
			return;

		auto* sharedBuffer = state->sharedDataCB->CB();
		context->VSSetConstantBuffers(5, 1, &sharedBuffer);
		// The glare's DSV is kMAIN in third person and the z-prepass copy in first person; D3D nulls an SRV of the bound DSV, so read the other
		auto* shadowState = globals::game::shadowState;
		const uint32_t boundDepth = globals::game::isVR ? shadowState->GetVRRuntimeData().depthStencil : shadowState->GetRuntimeData().depthStencil;
		const auto readDepth = boundDepth == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN ? RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY : RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
		auto* depthSRV = Util::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[readDepth].depthSRV);
		context->VSSetShaderResources(17, 1, &depthSRV);
	}

	void BindGrassResources()
	{
		auto* state = globals::state;
		ID3D11Buffer* buffers[] = { state->permutationCB->CB(), state->sharedDataCB->CB(), state->featureDataCB->CB() };
		globals::d3d::context->VSSetConstantBuffers(4, static_cast<UINT>(std::size(buffers)), buffers);

		BindGrassLighting(false);
	}

	void BindGrassLighting(bool a_compute)
	{
		auto* context = globals::d3d::context;
		const auto setShaderResources = a_compute ? &ID3D11DeviceContext::CSSetShaderResources : &ID3D11DeviceContext::VSSetShaderResources;
		const auto setSamplers = a_compute ? &ID3D11DeviceContext::CSSetSamplers : &ID3D11DeviceContext::VSSetSamplers;

		const auto bind = [&](UINT a_slot, const auto& a_texture) {
			ID3D11ShaderResourceView* srv = a_texture ? a_texture->srv.get() : nullptr;
			(context->*setShaderResources)(a_slot, 1, &srv);
		};

		auto& cloudShadows = globals::features::cloudShadows;
		auto& physicalSky = globals::features::physicalSky;
		auto& skylighting = globals::features::skylighting;
		auto& terrainShadows = globals::features::terrainShadows;

		ID3D11SamplerState* samplers[] = { globals::deferred->linearSampler.get(), skylighting.linearWrapSampler.get() };
		(context->*setSamplers)(0, static_cast<UINT>(std::size(samplers)), samplers);

		// Matches CloudShadows::BindOcclusion, so grass drops stale clouds with everything else.
		bind(25, cloudShadows.captureWindow.IsCurrent(WaterReflectionCubemapFix::GetCaptureFrame()) ? cloudShadows.texCubemapCloudOccCopy.get() : nullptr);
		const auto probes = skylighting.GetProbeSRVs();
		(context->*setShaderResources)(50, static_cast<UINT>(probes.size()), probes.data());
		bind(54, physicalSky.texDirLightTr);
		bind(60, terrainShadows.IsShadowMapReady() ? terrainShadows.texShadowHeight.get() : nullptr);
		bind(69, physicalSky.texCloudShadowMean);
		bind(112, physicalSky.texShadowVolume);
		ID3D11ShaderResourceView* distantShadowMaps = globals::features::lodShadows.GetMapDataSRV();
		(context->*setShaderResources)(118, 1, &distantShadowMaps);
	}

	void BindDrawResources()
	{
		if (!globals::shaderCache->IsEnabled())
			return;

		const auto* state = globals::state;
		const auto* shader = state->currentShader;
		if (!state->customPixelShader || !shader || shader->shaderType.get() != RE::BSShader::Type::ImageSpace)
			return;

		if (std::string_view(static_cast<const RE::BSImagespaceShader*>(shader)->name) == "BSImagespaceShaderReflectionsRayTracing") {
			auto* reflections = Util::AsReal(globals::game::renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].SRV);
			globals::d3d::context->PSSetShaderResources(4, 1, &reflections);
			globals::game::shadowState->GetRuntimeData().PSResourceModifiedBits |= (1u << 4);
		}
	}
}
