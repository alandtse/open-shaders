#include "VoxelClipmap.h"

#include "../OrthographicHeightField.h"
#include "../RadialDepthCubemap.h"
#include "Deferred.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>

namespace ScreenSpacePhysicalParticles
{
	void VoxelClipmap::SetupResources()
	{
		auto* device = globals::d3d::device;
		if (!device || boundaryCB)
			return;
		boundaryCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BoundaryCB>(), "SSPP::FieldBoundaryCB");
		debugCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<DebugCB>(), "SSPP::VoxelDebugCB");
		D3D11_DEPTH_STENCIL_DESC depth{};
		depth.DepthEnable = true;
		depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&depth, debugDepthState.put()));
		Util::SetResourceName(debugDepthState.get(), "SSPP::VoxelDebugDepth");
		D3D11_RASTERIZER_DESC raster{};
		raster.FillMode = D3D11_FILL_SOLID;
		raster.CullMode = D3D11_CULL_BACK;
		raster.DepthClipEnable = true;
		DX::ThrowIfFailed(device->CreateRasterizerState(&raster, debugRasterizer.put()));
		Util::SetResourceName(debugRasterizer.get(), "SSPP::VoxelDebugRasterizer");
		D3D11_BLEND_DESC blend{};
		auto& target = blend.RenderTarget[0];
		target.BlendEnable = true;
		target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
		target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		target.BlendOp = D3D11_BLEND_OP_ADD;
		target.SrcBlendAlpha = D3D11_BLEND_ONE;
		target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(device->CreateBlendState(&blend, debugBlendState.put()));
		Util::SetResourceName(debugBlendState.get(), "SSPP::VoxelDebugBlend");
		EnsureShaders();
	}

	void VoxelClipmap::EnsureShaders()
	{
		if (!boundaryCS)
			boundaryCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Fields\\DepthBoundaryCS.hlsl", {}, "cs_5_0", "Main")));
		if (!debugVS)
			debugVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Fields\\VoxelDebug.hlsl", { { "VSHADER", "" } }, "vs_5_0", "VSMain")));
		if (!debugGS)
			debugGS.attach(static_cast<ID3D11GeometryShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Fields\\VoxelDebug.hlsl", { { "GSHADER", "" } }, "gs_5_0", "GSMain")));
		if (!debugPS)
			debugPS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Fields\\VoxelDebug.hlsl", { { "PSHADER", "" } }, "ps_5_0", "PSMain")));
	}

	std::uint32_t VoxelClipmap::RequestedDimension(std::uint32_t a_index) const noexcept
	{
		return std::clamp(settings.dimensions[a_index], 8U, kMaximumDimension);
	}

	std::uint32_t VoxelClipmap::RequestedHeight(std::uint32_t a_index) const noexcept
	{
		return std::clamp(settings.heights[a_index], 1U, kMaximumHeight);
	}

	void VoxelClipmap::NormalizeSettings() noexcept
	{
		float innerHalfWidth = 0.0F;
		float innerHalfHeight = 0.0F;
		float minimumSize = kMinimumCellSize;
		for (std::uint32_t i = 0; i < kCascadeCount; ++i) {
			auto& size = settings.cellSizes[i];
			settings.dimensions[i] = RequestedDimension(i);
			settings.heights[i] = RequestedHeight(i);
			const float enclosingSize = std::max(2.0F * innerHalfWidth / settings.dimensions[i],
				2.0F * innerHalfHeight / settings.heights[i]);
			minimumSize = std::ceil(std::max(minimumSize, enclosingSize));
			size = std::clamp(std::isfinite(size) ? std::round(size) : minimumSize, minimumSize, std::max(minimumSize, kMaximumCellSize));
			innerHalfWidth = settings.dimensions[i] * size * 0.5F;
			innerHalfHeight = settings.heights[i] * size * 0.5F;
			minimumSize = size;
		}
	}

	void VoxelClipmap::EnsureVolume(std::uint32_t a_index, std::uint32_t a_dimension, std::uint32_t a_height)
	{
		if (allocatedDimensions[a_index] == a_dimension && allocatedHeights[a_index] == a_height)
			return;
		D3D11_TEXTURE3D_DESC desc{};
		desc.Width = desc.Height = a_dimension;
		desc.Depth = a_height;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_R32_UINT;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		winrt::com_ptr<ID3D11Texture3D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		DX::ThrowIfFailed(globals::d3d::device->CreateTexture3D(&desc, nullptr, texture.put()));
		DX::ThrowIfFailed(globals::d3d::device->CreateShaderResourceView(texture.get(), nullptr, srv.put()));
		DX::ThrowIfFailed(globals::d3d::device->CreateUnorderedAccessView(texture.get(), nullptr, uav.put()));
		Util::SetResourceName(texture.get(), "SSPP::VoxelOccupancy[%u]", a_index);
		Util::SetResourceName(srv.get(), "SSPP::VoxelOccupancy[%u] SRV", a_index);
		Util::SetResourceName(uav.get(), "SSPP::VoxelOccupancy[%u] UAV", a_index);
		textures[a_index] = std::move(texture);
		srvs[a_index] = std::move(srv);
		uavs[a_index] = std::move(uav);
		allocatedDimensions[a_index] = a_dimension;
		allocatedHeights[a_index] = a_height;
	}

	void VoxelClipmap::UpdateFromDepth(float3 a_playerPosition, std::uint32_t a_frame)
	{
		SetupResources();
		if (!boundaryCB ||
			!std::isfinite(a_playerPosition.x) || !std::isfinite(a_playerPosition.y) || !std::isfinite(a_playerPosition.z))
			return;
		EnsureShaders();
		if (!boundaryCS)
			return;
		auto& depth = RadialDepthCubemap::GetSingleton();
		auto& height = OrthographicHeightField::GetSingleton();
		BoundaryCB constants{};
		constants.radialOrigin = depth.Origin();
		constants.radialRange = depth.Range();
		constants.sceneAvailable = depth.Ready() && depth.SRV();
		constants.heightAvailable = height.Ready() && height.SRV() && height.OcclusionSRV();
		constants.heightCenter = height.Center();
		constants.heightHalfExtent = height.HalfExtent();
		constants.heightTexelSize = height.TexelSize();
		NormalizeSettings();
		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* nullSRVs[8]{};
		context->GSSetShaderResources(0, 2, nullSRVs);
		context->CSSetShaderResources(0, 8, nullSRVs);
		ID3D11ShaderResourceView* inputs[]{ constants.sceneAvailable ? depth.SRV() : nullptr,
			constants.heightAvailable ? height.SRV() : nullptr, constants.heightAvailable ? height.OcclusionSRV() : nullptr };
		context->CSSetShaderResources(0, 3, inputs);
		context->CSSetShader(boundaryCS.get(), nullptr, 0);
		ID3D11Buffer* buffer = boundaryCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);
		for (std::uint32_t i = 0; i < kCascadeCount; ++i) {
			CascadeInfo next{};
			next.dimension = RequestedDimension(i);
			next.height = RequestedHeight(i);
			next.cellSize = settings.cellSizes[i];
			const float half = next.dimension * 0.5F;
			next.origin = float3{ (std::floor(a_playerPosition.x / next.cellSize) - half) * next.cellSize,
				(std::floor(a_playerPosition.y / next.cellSize) - half) * next.cellSize,
				(std::floor(a_playerPosition.z / next.cellSize + 0.5F) - next.height * 0.5F) * next.cellSize };
			EnsureVolume(i, next.dimension, next.height);
			constants.origin = next.origin;
			constants.cellSize = next.cellSize;
			constants.dimension = next.dimension;
			constants.height = next.height;
			boundaryCB->Update(constants);
			auto* output = uavs[i].get();
			context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			context->Dispatch((next.dimension + 3U) / 4U, (next.dimension + 3U) / 4U, (next.height + 3U) / 4U);
			cascades[i] = next;
			lastCaptureFrames[i] = a_frame;
			cascadeStats[i] = {};
			cascadeStats[i].dirtyVoxels = next.dimension * next.dimension * next.height;
		}
		ID3D11UnorderedAccessView* nullUAV{};
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->CSSetShaderResources(0, 3, nullSRVs);
		context->CSSetShader(nullptr, nullptr, 0);
		ready = true;
		++revision;
	}

	void VoxelClipmap::Reset() noexcept
	{
		ready = false;
		cascadeStats = {};
		++revision;
	}

	void VoxelClipmap::ClearShaderCache()
	{
		boundaryCS = nullptr;
		debugVS = nullptr;
		debugGS = nullptr;
		debugPS = nullptr;
		Reset();
	}

	void VoxelClipmap::DrawDebug(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo)
	{
		if (!settings.debug || !ready)
			return;
		std::array<ID3D11ShaderResourceView*, kCascadeCount> sources{};
		for (std::uint32_t index = 0; index < kCascadeCount; ++index)
			sources[index] = srvs[index].get();
		DrawDebugInternal(sources, cascades, settings.debugOpacity, 1.0F, false, a_camera, a_stereo);
	}

	void VoxelClipmap::DrawForceDebug(
		const std::array<ID3D11ShaderResourceView*, kCascadeCount>& a_velocities,
		const std::array<CascadeInfo, kCascadeCount>& a_cascades, float a_opacity, float a_maxSpeed,
		ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo)
	{
		DrawDebugInternal(a_velocities, a_cascades, a_opacity, a_maxSpeed, true, a_camera, a_stereo);
	}

	void VoxelClipmap::DrawDebugInternal(
		const std::array<ID3D11ShaderResourceView*, kCascadeCount>& a_sources,
		const std::array<CascadeInfo, kCascadeCount>& a_cascades,
		float a_opacity, float a_maxSpeed, bool a_force, ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo)
	{
		EnsureShaders();
		if (!debugVS || !debugGS || !debugPS || !globals::game::renderer || !globals::deferred || !globals::game::graphicsState)
			return;
		auto* gameRenderer = globals::game::renderer;
		auto& target = gameRenderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]];
		auto& depth = gameRenderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		if (!target.RTV)
			return;
		auto* context = globals::d3d::context;
		auto* rtv = Util::AsReal(target.RTV);
		context->OMSetRenderTargets(1, &rtv, Util::AsReal(depth.readOnlyViews[0] ? depth.readOnlyViews[0] : depth.views[0]));
		auto resolution = Util::ConvertToDynamic(globals::state->screenSize,
			true);
		const D3D11_VIEWPORT viewport{ 0, 0, resolution.x, resolution.y, 0, 1 };
		context->RSSetViewports(1, &viewport);
		context->RSSetState(debugRasterizer.get());
		context->OMSetDepthStencilState(debugDepthState.get(), 0);
		context->OMSetBlendState(debugBlendState.get(), nullptr, 0xFFFFFFFFU);
		context->HSSetShader(nullptr, nullptr, 0);
		context->DSSetShader(nullptr, nullptr, 0);
		context->VSSetShader(debugVS.get(), nullptr, 0);
		context->GSSetShader(debugGS.get(), nullptr, 0);
		context->PSSetShader(debugPS.get(), nullptr, 0);
		context->IASetInputLayout(nullptr);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
		ID3D11Buffer* constants = debugCB->CB();
		context->GSSetConstantBuffers(0, 1, &constants);
		context->GSSetConstantBuffers(12, 1, &a_camera);
		context->GSSetConstantBuffers(13, 1, &a_stereo);
		const std::uint32_t eyeCount = globals::game::isVR ? 2U : 1U;
		for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
			if (!a_sources[index] || a_cascades[index].cellSize <= 0)
				continue;
			DebugCB data{};
			data.origin = a_cascades[index].origin;
			data.cellSize = a_cascades[index].cellSize;
			if (index > 0) {
				data.finerOrigin = a_cascades[index - 1].origin;
				data.finerExtent = a_cascades[index - 1].cellSize * a_cascades[index - 1].dimension;
				data.finerHeight = a_cascades[index - 1].cellSize * a_cascades[index - 1].height;
			}
			data.opacity = std::clamp(a_opacity, 0.0F, 1.0F);
			data.inverseMaxSpeed = 1.0F / std::max(a_maxSpeed, 0.01F);
			data.mode = a_force ? 1U : 0U;
			data.cascade = index;
			data.viewportSize = resolution;
			debugCB->Update(data);
			ID3D11ShaderResourceView* sources[]{ a_force ? nullptr : a_sources[index], a_force ? a_sources[index] : nullptr };
			context->GSSetShaderResources(0, 2, sources);
			const auto dimension = a_cascades[index].dimension;
			context->DrawInstanced(dimension * dimension * a_cascades[index].height, eyeCount, 0, 0);
		}
		ID3D11ShaderResourceView* nullSRVs[2]{};
		context->GSSetShaderResources(0, 2, nullSRVs);
		context->GSSetShader(nullptr, nullptr, 0);
	}
}
