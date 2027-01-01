#include "HiZPyramid.h"

#include "Features/TerrainBlending.h"
#include "GpuPass.h"
#include "State.h"
#include "Utils/RenderExtent.h"

void HiZPyramid::SetupResources()
{
	paramsCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BaseParams>(), "HiZPyramid::ParamsCB");

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, pointClampSampler.put()));
	Util::SetResourceName(pointClampSampler.get(), "HiZPyramid::PointClampSampler");

	baseCS.Get(L"Data\\Shaders\\Common\\HiZ\\GrassHiZCS.hlsl", {}, "cs_5_0");
	spdCS.Get(L"Data\\Shaders\\Common\\HiZ\\SPD.hlsl", {}, "cs_5_0");
}

void HiZPyramid::ClearShaderCache()
{
	baseCS.Reset();
	spdCS.Reset();
	baseCSFailureLogged = false;
	spdCSFailureLogged = false;
	valid = false;
	builtFrame = UINT32_MAX;
}

ID3D11ShaderResourceView* HiZPyramid::GetSRV() const
{
	return IsValid() && texture ? texture->srv.get() : nullptr;
}

bool HiZPyramid::IsValid() const
{
	return valid && builtFrame == globals::state->frameCount;
}

ID3D11ShaderResourceView* HiZPyramid::GetSourceDepthSRV()
{
	// Bypass Terrain Blending's replacement SRV.
	auto& terrainBlending = globals::features::terrainBlending;
	if (terrainBlending.loaded && terrainBlending.settings.Enabled && terrainBlending.prepassSRVBackup)
		return terrainBlending.prepassSRVBackup;

	if (auto* renderer = globals::game::renderer)
		return Util::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV);

	return nullptr;
}

ID3D11ShaderResourceView* HiZPyramid::GetLiveDepthSRV()
{
	// Terrain Blending retains the original kMAIN SRV.
	auto& terrainBlending = globals::features::terrainBlending;
	if (terrainBlending.loaded && terrainBlending.depthSRVBackup)
		return terrainBlending.depthSRVBackup;

	auto* renderer = globals::game::renderer;
	if (!renderer)
		return nullptr;

	return Util::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
}

ID3D11ShaderResourceView* HiZPyramid::GetTerrainDepthSRV()
{
	auto& terrainBlending = globals::features::terrainBlending;
	return terrainBlending.BlendsDepth() && terrainBlending.renderDepth ? terrainBlending.terrainDepthSRV.get() : nullptr;
}

bool HiZPyramid::CreateTexture(ID3D11Device* device, uint32_t dstW, uint32_t dstH, uint32_t outputMipCount)
{
	D3D11_TEXTURE2D_DESC textureDesc{};
	textureDesc.Width = dstW;
	textureDesc.Height = dstH;
	textureDesc.MipLevels = Util::MipChainLength(dstW, dstH, outputMipCount + 1);
	outputMipCount = textureDesc.MipLevels - 1;
	textureDesc.ArraySize = 1;
	textureDesc.Format = DXGI_FORMAT_R32_FLOAT;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Usage = D3D11_USAGE_DEFAULT;
	textureDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

	try {
		auto newTexture = std::make_unique<Texture2D>(textureDesc, "HiZPyramid::Texture");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = textureDesc.MipLevels;
		newTexture->CreateSRV(srvDesc);

		// Restrict SPD reads to mip 0 so they cannot overlap its output UAVs.
		winrt::com_ptr<ID3D11ShaderResourceView> newMip0SRV;
		srvDesc.Texture2D.MipLevels = 1;
		DX::ThrowIfFailed(device->CreateShaderResourceView(newTexture->resource.get(), &srvDesc, newMip0SRV.put()));
		Util::SetResourceName(newMip0SRV.get(), "HiZPyramid::Texture Mip0 SRV");

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		newTexture->CreateUAV(uavDesc);

		decltype(outputUAVs) newOutputUAVs(outputMipCount);
		for (uint32_t i = 0; i < outputMipCount; ++i) {
			uavDesc.Texture2D.MipSlice = i + 1;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(newTexture->resource.get(), &uavDesc, newOutputUAVs[i].put()));
			Util::SetResourceName(newOutputUAVs[i].get(), "HiZPyramid::Texture Mip%u UAV", i + 1);
		}

		// Replace resources only after every view was created.
		texture = std::move(newTexture);
		mip0SRV = std::move(newMip0SRV);
		outputUAVs = std::move(newOutputUAVs);

		logger::debug("[HiZ Pyramid] Created {}x{} texture with {} mip levels", dstW, dstH, textureDesc.MipLevels);
		return true;

	} catch (...) {
		logger::error("[HiZ Pyramid] Texture or view creation failed");
		return false;
	}
}

bool HiZPyramid::Build(ID3D11Device* device, ID3D11DeviceContext* ctx, bool forceRefresh)
{
	const uint32_t currentFrame = globals::state->frameCount;
	if (!forceRefresh && builtFrame == currentFrame)
		return valid;

	valid = false;

	if (!paramsCB || !globals::game::renderer)
		return false;

	const float2 screenSize = globals::state->screenSize;
	// Depth uses the scaled viewport even while dynamic resolution is locked.
	const auto renderSize = Util::ConvertToDynamic(screenSize, true);

	const uint32_t srcW = std::max(1u, (uint32_t)std::lround(renderSize.x));
	const uint32_t srcH = std::max(1u, (uint32_t)std::lround(renderSize.y));

	const uint32_t validW = (srcW + kDownsampleFactor - 1) / kDownsampleFactor;
	const uint32_t validH = (srcH + kDownsampleFactor - 1) / kDownsampleFactor;

	usingLiveDepth = true;
	ID3D11ShaderResourceView* srcSRV = GetLiveDepthSRV();
	if (!srcSRV) {
		usingLiveDepth = false;
		srcSRV = GetSourceDepthSRV();
	}
	if (!srcSRV)
		return false;

	// Full-resolution allocation avoids resizing as dynamic resolution changes.
	const auto padToTile = [](uint32_t v) { return (v + kTileSize - 1) & ~(kTileSize - 1); };
	const uint32_t padW = padToTile(((uint32_t)screenSize.x + kDownsampleFactor - 1) / kDownsampleFactor);
	const uint32_t padH = padToTile(((uint32_t)screenSize.y + kDownsampleFactor - 1) / kDownsampleFactor);

	if (!padW || !padH)
		return false;
	if ((!texture || texture->desc.Width != padW || texture->desc.Height != padH) && !CreateTexture(device, padW, padH, kOutputMipCount))
		return false;

	width = validW;
	height = validH;
	// Preserve fractional tiles to keep UVs aligned with source depth.
	uvScale = float2{ (float)srcW / kDownsampleFactor, (float)srcH / kDownsampleFactor };

	auto* baseShader = baseCS.Get(L"Data\\Shaders\\Common\\HiZ\\GrassHiZCS.hlsl", {}, "cs_5_0");
	if (!baseShader) {
		if (!baseCS.Pending() && !baseCSFailureLogged) {
			baseCSFailureLogged = true;
			logger::error("[HiZ Pyramid] HiZ CS load failed ; occlusion culling disabled");
		}
		return false;
	}

	auto* spdShader = spdCS.Get(L"Data\\Shaders\\Common\\HiZ\\SPD.hlsl", {}, "cs_5_0");
	if (!spdShader && spdCS.Pending())
		return false;
	if (!spdShader && !spdCSFailureLogged) {
		spdCSFailureLogged = true;
		logger::error("[HiZ Pyramid] SPD load failed ; large instances will not be occlusion culled");
	}

	ID3D11ShaderResourceView* baseSRVs[2] = { srcSRV, usingLiveDepth ? GetTerrainDepthSRV() : nullptr };

	D3D11_TEXTURE2D_DESC sourceDesc{};
	if (!Util::GetTexture2DDesc(srcSRV, sourceDesc))
		return false;

	paramsCB->Update(BaseParams{ srcW, srcH, padW, padH, 1.0f / sourceDesc.Width, 1.0f / sourceDesc.Height, baseSRVs[1] ? 1u : 0u, 0 });

	ID3D11UnorderedAccessView* nullUAVs[kOutputMipCount]{};
	ID3D11ShaderResourceView* nullSRVs[2]{};
	ID3D11SamplerState* nullSampler = nullptr;
	ctx->CSSetUnorderedAccessViews(0, kOutputMipCount, nullUAVs, nullptr);

	{
		CS_GPU_PASS("HiZPyramid::Base");
		// Detach kMAIN's DSV before sampling its depth.
		ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		ID3D11DepthStencilView* dsv = nullptr;
		if (usingLiveDepth) {
			ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
		}

		ID3D11Buffer* cb = paramsCB->CB();
		ID3D11UnorderedAccessView* baseUAV = texture->uav.get();
		ID3D11SamplerState* sampler = pointClampSampler.get();
		ctx->CSSetShader(baseShader, nullptr, 0);
		ctx->CSSetConstantBuffers(0, 1, &cb);
		ctx->CSSetSamplers(0, 1, &sampler);
		ctx->CSSetShaderResources(0, 2, baseSRVs);
		ctx->CSSetUnorderedAccessViews(0, 1, &baseUAV, nullptr);
		ctx->Dispatch((padW + 7) / 8, (padH + 7) / 8, 1);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
		ctx->CSSetShaderResources(0, 2, nullSRVs);
		ctx->CSSetSamplers(0, 1, &nullSampler);

		if (usingLiveDepth) {
			ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
			for (auto* rtv : rtvs) {
				if (rtv)
					rtv->Release();
			}
			if (dsv)
				dsv->Release();
		}
	}

	// Each group reduces one 64x64 base tile in shared memory.
	if (spdShader) {
		CS_GPU_PASS("HiZPyramid::Mips");

		const uint32_t groupsX = padW / kTileSize;
		const uint32_t groupsY = padH / kTileSize;
		const uint32_t outputMips = GetMipCount() - 1;

		paramsCB->Update(SPDParams{ padW, padH, outputMips, groupsX * groupsY });

		ID3D11UnorderedAccessView* spdUAVs[kOutputMipCount]{};
		for (uint32_t i = 0; i < outputMips; ++i)
			spdUAVs[i] = outputUAVs[i].get();
		ID3D11ShaderResourceView* spdSourceSRV = mip0SRV.get();

		ctx->CSSetShader(spdShader, nullptr, 0);
		ctx->CSSetShaderResources(0, 1, &spdSourceSRV);
		ctx->CSSetUnorderedAccessViews(0, kOutputMipCount, spdUAVs, nullptr);
		ctx->Dispatch(groupsX, groupsY, 1);

		ctx->CSSetUnorderedAccessViews(0, kOutputMipCount, nullUAVs, nullptr);
		ctx->CSSetShaderResources(0, 1, nullSRVs);
	}

	valid = true;
	builtFrame = currentFrame;
	return true;
}
