#include "SceneOverlay.h"

#include "Deferred.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

namespace ScreenSpacePhysicalParticles
{
	void SceneOverlay::EnsureStates()
	{
		if (rasterizerState)
			return;
		D3D11_BLEND_DESC blend{};
		auto& target = blend.RenderTarget[0];
		target.BlendEnable = true;
		target.SrcBlend = D3D11_BLEND_ONE;
		target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		target.BlendOp = D3D11_BLEND_OP_ADD;
		target.SrcBlendAlpha = D3D11_BLEND_ZERO;
		target.DestBlendAlpha = D3D11_BLEND_ONE;
		target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&blend, blendState.put()));
		Util::SetResourceName(blendState.get(), "%s::Blend", name);
		const D3D11_DEPTH_STENCIL_DESC depth{};
		DX::ThrowIfFailed(globals::d3d::device->CreateDepthStencilState(&depth, depthState.put()));
		Util::SetResourceName(depthState.get(), "%s::NoDepth", name);
		D3D11_RASTERIZER_DESC rasterizer{};
		rasterizer.FillMode = D3D11_FILL_SOLID;
		rasterizer.CullMode = cullMode;
		rasterizer.DepthClipEnable = clipsDepth;
		DX::ThrowIfFailed(globals::d3d::device->CreateRasterizerState(&rasterizer, rasterizerState.put()));
		Util::SetResourceName(rasterizerState.get(), "%s::Rasterizer", name);
	}

	bool SceneOverlay::Bind(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo)
	{
		auto& game = *globals::game::renderer;
		ID3D11RenderTargetView* target = Util::AsReal(game.GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]].RTV);
		ID3D11ShaderResourceView* sceneDepth = Util::AsReal(game.GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
		if (!target || !sceneDepth)
			return false;
		EnsureStates();
		auto* context = globals::d3d::context;
		context->OMSetRenderTargets(1, &target, nullptr);
		context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFFU);
		context->OMSetDepthStencilState(depthState.get(), 0);
		context->RSSetState(rasterizerState.get());
		const auto resolution = Util::ConvertToDynamic(globals::state->screenSize, true);
		const D3D11_VIEWPORT viewport{ 0, 0, resolution.x, resolution.y, 0, 1 };
		context->RSSetViewports(1, &viewport);
		context->IASetInputLayout(nullptr);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		context->VSSetConstantBuffers(kCameraSlot, 1, &a_camera);
		context->PSSetConstantBuffers(kCameraSlot, 1, &a_camera);
		context->VSSetConstantBuffers(kStereoSlot, 1, &a_stereo);
		context->PSSetConstantBuffers(kStereoSlot, 1, &a_stereo);
		ID3D11Buffer* shared[]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
		context->PSSetConstantBuffers(kSharedDataSlot, 2, shared);
		context->PSSetShaderResources(kSceneDepthSlot, 1, &sceneDepth);
		ID3D11SamplerState* sampler = globals::deferred->linearSampler;
		context->PSSetSamplers(0, 1, &sampler);
		return true;
	}

	void SceneOverlay::Unbind()
	{
		ID3D11ShaderResourceView* nullSRV{};
		globals::d3d::context->PSSetShaderResources(kSceneDepthSlot, 1, &nullSRV);
	}
}
