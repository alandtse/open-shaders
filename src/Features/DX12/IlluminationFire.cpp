#include "IlluminationFire.h"

#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "Deferred.h"
#include "Features/Effects11.h"
#include "Features/NativeLLF/NativeLightRenderer.h"
#include "Features/WetnessEffects.h"
#include "Globals.h"
#include "GpuPass.h"
#include "IlluminationMaterialPolicy.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace DX12
{
	namespace
	{
		using InstanceData = std::array<FireSource, kFireCapacity>;
		constexpr UINT kSharedSlot = 5;
		constexpr UINT kCameraSlot = 12;
		constexpr UINT kQuadVertices = 6;
	}

	void IlluminationFire::UpdateShaders()
	{
		shaders.Update([this](Util::AsyncShaderSet& queue) {
			Util::AsyncShaderSet::Defines defines;
			if (globals::features::wetnessEffects.loaded)
				defines.emplace_back("WETNESS_EFFECTS", "");
			if (globals::features::effects11.loaded)
				defines.emplace_back("EFFECTS11", "");
			queue.Add<ID3D11VertexShader>(vertex, L"Data\\Shaders\\DX12NativeScene\\RenderFire.hlsl", defines);
			queue.Add<ID3D11PixelShader>(pixel, L"Data\\Shaders\\DX12NativeScene\\RenderFire.hlsl", std::move(defines));
		});
	}

	void IlluminationFire::SetupResources()
	{
		ClearShaderCache();
		auto* device = globals::d3d::device;
		auto* context = globals::d3d::context;
		if (!device || !context)
			return;

		isolation.Reset();
		winrt::com_ptr<ID3D11Device1> device1;
		winrt::com_ptr<ID3D11DeviceContext1> context1;
		if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(device1.put()))) &&
			SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(context1.put()))))
			isolation.Initialize(device1.get(), context1.get(), "IlluminationFire::ContextState");

		camera = nullptr;
		instances = std::make_unique<ConstantBuffer>(ConstantBufferDesc<InstanceData>(), "IlluminationFire::Instances");
		CD3D11_BLEND_DESC blendDesc(D3D11_DEFAULT);
		auto& color = blendDesc.RenderTarget[0];
		color.BlendEnable = TRUE;
		color.SrcBlend = D3D11_BLEND_ONE;
		color.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		color.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		blend = nullptr;
		DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, blend.put()));
		Util::SetResourceName(blend.get(), "IlluminationFire::Premultiplied");

		CD3D11_DEPTH_STENCIL_DESC depthDesc(D3D11_DEFAULT);
		depthDesc.DepthEnable = FALSE;
		depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depth = nullptr;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&depthDesc, depth.put()));
		Util::SetResourceName(depth.get(), "IlluminationFire::DepthDisabled");

		CD3D11_RASTERIZER_DESC rasterDesc(D3D11_DEFAULT);
		rasterDesc.CullMode = D3D11_CULL_NONE;
		rasterizer = nullptr;
		DX::ThrowIfFailed(device->CreateRasterizerState(&rasterDesc, rasterizer.put()));
		Util::SetResourceName(rasterizer.get(), "IlluminationFire::TwoSided");
		UpdateShaders();
	}

	void IlluminationFire::ClearShaderCache()
	{
		NativeLLF::GetRenderer().ClearFire();
		collecting = false;
		sources.Clear();
		target = nullptr;
		sceneDepth = nullptr;
		shaders.Cancel();
		vertex = nullptr;
		pixel = nullptr;
	}

	void IlluminationFire::BeginWorld()
	{
		sources.Clear();
		target = nullptr;
		sceneDepth = nullptr;
		collecting = false;
		if (!instances || !blend || !depth || !rasterizer || !globals::shaderCache || !globals::shaderCache->IsEnabled())
			return;
		UpdateShaders();
		collecting = vertex && pixel;
	}

	bool IlluminationFire::SnapshotView()
	{
		auto* renderer = globals::game::renderer;
		auto* state = globals::state;
		if (!renderer || !state || !globals::game::graphicsState || !globals::game::shadowState ||
			!state->sharedDataCB || !state->featureDataCB)
			return false;
		auto* frame = *globals::game::perFrame;
		auto* color = Util::AsReal(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN].RTV);
		auto* z = Util::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
		const auto size = Util::ConvertToDynamic(state->screenSize, true);
		const auto origin = Util::GetEyePosition(0);
		if (!frame || !color || !z || !Util::IsFinite(origin) || !Util::AreFinite(size.x, size.y) || size.x <= 0 || size.y <= 0)
			return false;

		if (!camera) {
			D3D11_BUFFER_DESC desc{};
			frame->GetDesc(&desc);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.CPUAccessFlags = 0;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, camera.put())))
				return false;
			Util::SetResourceName(camera.get(), "IlluminationFire::WorldCamera");
		}
		// The engine can replace its camera constants before PostWorld.
		globals::d3d::context->CopyResource(camera.get(), frame);
		target.copy_from(color);
		sceneDepth.copy_from(z);
		viewport = { 0, 0, size.x, size.y, 0, 1 };
		eye = float3{ origin.x, origin.y, origin.z };
		return true;
	}

	bool IlluminationFire::Capture(const RE::BSRenderPass& pass, uint32_t flags)
	{
		if (!collecting || !(flags & kIlluminationFire) || !globals::deferred || globals::deferred->deferredPass ||
			!globals::deferred->sceneDepthFinal || !IsIlluminationWorldDraw(*globals::state))
			return false;
		if (!target && !SnapshotView()) {
			collecting = false;
			return false;
		}
		return sources.Capture(pass, flags);
	}

	void IlluminationFire::Draw()
	{
		const auto color = std::move(target);
		const auto z = std::move(sceneDepth);
		if (!std::exchange(collecting, false) || sources.Get().empty())
			return;
		CS_GPU_PASS("IlluminationFire::Draw");
		InstanceData upload;
		auto sorted = std::span{ upload }.first(sources.Get().size());
		std::ranges::copy(sources.Get(), sorted.begin());
		std::ranges::sort(sorted, std::greater{}, [this](const FireSource& source) {
			const auto& p = source.baseHeight;
			return (float3{ p.x, p.y, p.z + 0.5f * p.w } - eye).LengthSquared();
		});
		instances->Update(sorted.data(), sorted.size_bytes());

		auto* context = globals::d3d::context;
		Util::ScopedContextStateSwap swap(isolation);
		std::optional<Util::FullscreenPassScope> backup;
		if (!swap.Active()) {
			backup.emplace(context);
			context->HSSetShader(nullptr, nullptr, 0);
			context->DSSetShader(nullptr, nullptr, 0);
			context->GSSetShader(nullptr, nullptr, 0);
		}
		auto* output = color.get();
		context->OMSetRenderTargets(1, &output, nullptr);
		context->OMSetDepthStencilState(depth.get(), 0);
		context->OMSetBlendState(blend.get(), nullptr, D3D11_DEFAULT_SAMPLE_MASK);
		context->RSSetState(rasterizer.get());
		context->RSSetViewports(1, &viewport);
		context->IASetInputLayout(nullptr);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		context->VSSetShader(vertex.get(), nullptr, 0);
		context->PSSetShader(pixel.get(), nullptr, 0);
		auto* data = instances->CB();
		auto* frame = camera.get();
		ID3D11Buffer* shared[]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
		context->VSSetConstantBuffers(0, 1, &data);
		context->VSSetConstantBuffers(kSharedSlot, ARRAYSIZE(shared), shared);
		context->PSSetConstantBuffers(kSharedSlot, ARRAYSIZE(shared), shared);
		context->VSSetConstantBuffers(kCameraSlot, 1, &frame);
		context->PSSetConstantBuffers(kCameraSlot, 1, &frame);
		// Borrow the validated receiver only for this draw. Both slots are restored by FullscreenPassScope.
		ID3D11ShaderResourceView* depths[]{ globals::features::dx12NativeScene().IlluminationDepth(), z.get() };
		context->PSSetShaderResources(0, ARRAYSIZE(depths), depths);
		context->DrawInstanced(kQuadVertices, static_cast<UINT>(sorted.size()), 0, 0);
		NativeLLF::GetRenderer().RecordFire(sources.Get());
	}
}
