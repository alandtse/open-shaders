#include "CODBloom.h"

#include "Features/PostProcessing.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "RasterPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugView.h"
#include "Utils/RenderExtent.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CODBloom::Settings,
	Threshold,
	UpsampleRadius,
	BlendFactor,
	MipBlendFactor)

void CODBloom::DrawSettings()
{
	ImGui::SliderFloat(T("feature.post_processing.codbloom.threshold", "Threshold"), &settings.Threshold, -7.f, 23.f, "%+.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.threshold_hint", "Scene luminance threshold before exposure, using the Physical Sky / Linear Lighting unit scale. EV100 = log2(luminance in cd/m2) + 3 (K = 12.5); 0 EV100 = 0.125 cd/m2."));
	ImGui::SliderFloat(T("feature.post_processing.codbloom.upsampling_radius", "Upsampling Radius"), &settings.UpsampleRadius, 1.f, 5.f, "%.1f px");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.a_greater_radius_makes_the_bloom_slightly_blurrier", "A greater radius makes the bloom slightly blurrier."));

	ImGui::SliderFloat(T("feature.post_processing.codbloom.mix", "Mix"), &settings.BlendFactor, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.mix_tooltip", "How much bloom is blended over the image."));

	ImGui::SeparatorText(T("feature.post_processing.codbloom.section_levels", "Bloom Levels"));
	Util::SettingHint(T("feature.post_processing.codbloom.levels_hint", "Pick a level, then set its intensity. Higher levels control wider, softer bloom."), false);

	static int mipLevel = 1;
	const int maxMipLevel = static_cast<int>(settings.MipBlendFactor.size());
	if (mipLevel > maxMipLevel)
		mipLevel = maxMipLevel;
	ImGui::SliderInt(T("feature.post_processing.codbloom.mip_level", "Mip Level"), &mipLevel, 1, maxMipLevel, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.the_greater_the_level_the_blurrier_the_part", "The greater the level, the blurrier the part it controls"));
	{
		ImGui::SliderFloat(T("feature.post_processing.codbloom.mip_level_intensity", "Mip Level Intensity"), &settings.MipBlendFactor[mipLevel - 1], 0.f, 1.f, "%.2f");
	}
}

void CODBloom::DrawDebugSection()
{
	Util::SectionCard card("##CODBloomMips", ICON_TI_SPARKLES, T("feature.post_processing.codbloom.debug_card_mips", "Bloom Mips"));
	constexpr float kDebugMipPreviewScale = 0.2f;
	const float previewScale = kDebugMipPreviewScale * Util::GetUIScale();
	static int mip = 0;
	ImGui::SliderInt(T("feature.post_processing.codbloom.debug_mip_level", "Debug Mip Level"), &mip, 0, (int)mipCount - 1, "%d", ImGuiSliderFlags_NoInput | ImGuiSliderFlags_AlwaysClamp);
	Util::SettingHint(T("feature.post_processing.codbloom.debug_mip_hint", "Shows one mip of the bloom texture, from full size down to the smallest."), false);
	if (texBloomMipSRVs[mip] && texBloom)
		ImGui::Image(texBloomMipSRVs[mip].get(), { texBloom->desc.Width * previewScale, texBloom->desc.Height * previewScale });
}

void CODBloom::RestoreDefaultSettings()
{
	settings = {};
}

void CODBloom::LoadSettings(json& o_json)
{
	settings = o_json;
}

void CODBloom::SaveSettings(json& o_json)
{
	o_json = settings;
}

bool CODBloom::EnsureTextures()
{
	if (texBloom)
		return true;
	const uint32_t frame = globals::state->frameCount;
	if (frame - textureFailFrame < kTextureRetryFrames)
		return false;

	auto device = globals::d3d::device;
	try {
		// texBloom for bloom mip chain
		auto texDesc = owner->GetPipelineTextureDesc();

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};

		mipCount = Util::MipChainLength(texDesc.Width, texDesc.Height, s_BloomMips);
		texBloomMipSRVs = {};
		texBloomMipRTVs = {};
		texDesc.MipLevels = srvDesc.Texture2D.MipLevels = mipCount;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		texDesc.MiscFlags = 0;

		texBloom = std::make_unique<Texture2D>(texDesc, "Post Processing COD Bloom");
		texBloom->CreateSRV(srvDesc);

		// SRV for each mip
		for (uint i = 0; i < mipCount; i++) {
			D3D11_SHADER_RESOURCE_VIEW_DESC mipSrvDesc = {
				.Format = texDesc.Format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = i, .MipLevels = 1 }
			};
			DX::ThrowIfFailed(device->CreateShaderResourceView(texBloom->resource.get(), &mipSrvDesc, texBloomMipSRVs[i].put()));
			Util::SetResourceName(texBloomMipSRVs[i].get(), "Post Processing COD Bloom SRV mip%u", i);
		}

		// RTV for each mip
		for (uint i = 0; i < mipCount; i++) {
			D3D11_RENDER_TARGET_VIEW_DESC mipRtvDesc = {
				.Format = texDesc.Format,
				.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = i }
			};
			DX::ThrowIfFailed(device->CreateRenderTargetView(texBloom->resource.get(), &mipRtvDesc, texBloomMipRTVs[i].put()));
			Util::SetResourceName(texBloomMipRTVs[i].get(), "PostProcessing::CODBloom Mip %u RTV", i);
		}
	} catch (const std::exception& e) {
		logger::error("[PostProcessing] Could not create bloom textures: {}", e.what());
		ReleaseTextures();
		textureFailFrame = frame;
		return false;
	}
	return true;
}

void CODBloom::ReleaseTextures()
{
	outputReady = false;
	texBloomMipSRVs = {};
	texBloomMipRTVs = {};
	texBloom.reset();
}

void CODBloom::ReleaseIdleResources()
{
	if (texBloom && ++idleFrames > kIdleReleaseFrames)
		ReleaseTextures();
}

void CODBloom::SetupResources()
{
	auto device = globals::d3d::device;

	logger::debug("Creating buffers...");
	{
		bloomCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BloomCB>(), "Post Processing COD Bloom CB");
	}

	logger::debug("Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_BORDER,
			.AddressV = D3D11_TEXTURE_ADDRESS_BORDER,
			.AddressW = D3D11_TEXTURE_ADDRESS_BORDER,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};

		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, colorSampler.put()));
		Util::SetResourceName(colorSampler.get(), "Post Processing COD Bloom Color Sampler");
	}

	logger::debug("Creating blend states...");
	{
		// Upsample accumulate: out = PS_Out * 1 + dst * CurrentMipMult, with the
		// PS already scaling its output by UpsampleMult. Blend factor carries
		// CurrentMipMult (alpha factor 0 keeps the written alpha at 1).
		D3D11_BLEND_DESC blendDesc = {};
		blendDesc.RenderTarget[0].BlendEnable = TRUE;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_BLEND_FACTOR;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_BLEND_FACTOR;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

		DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, upsampleBlendState.put()));
		Util::SetResourceName(upsampleBlendState.get(), "PostProcessing::CODBloom Upsample Blend");
	}

	CompileRasterShaders();
}

void CODBloom::ClearShaderCache()
{
	outputReady = false;
	BumpShaderGeneration();
	{
		std::lock_guard lock(shaderMutex);
		Util::ClearShaders<ID3D11PixelShader>({ thresholdPS, downsamplePS, downsampleFirstMipPS, upsamplePS, compositePS });
	}

	globals::shaderCache->ClearStandaloneComputeCache(L"PostProcessing/CODBloom");
	CompileRasterShaders();
}

void CODBloom::CompileRasterShaders()
{
	const std::vector<PixelShaderCompileInfo> shaderInfos = {
		{ &thresholdPS, "bloom.ps.hlsl", {}, "PS_Threshold" },
		{ &downsamplePS, "bloom.ps.hlsl", {}, "PS_Downsample" },
		{ &downsampleFirstMipPS, "bloom.ps.hlsl", { { "FIRST_MIP", "" } }, "PS_Downsample" },
		{ &upsamplePS, "bloom.ps.hlsl", {}, "PS_Upsample" },
		{ &compositePS, "bloom.ps.hlsl", {}, "PS_Composite" }
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\CODBloom", {}, shaderInfos);
}

void CODBloom::Draw(TextureInfo& inout_tex)
{
	auto context = globals::d3d::context;

	if (!AllShadersReady({ &thresholdPS, &downsampleFirstMipPS, &downsamplePS, &upsamplePS }))
		return;
	if (!owner || !owner->GetFullscreenVS())
		return;
	idleFrames = 0;
	if (!EnsureTextures())
		return;

	CS_GPU_PASS("PostProcessing::CODBloom");

	// update cb
	BloomCB cbData = {
		.Threshold = exp2(settings.Threshold - 3.0f),
		.UpsampleRadius = settings.UpsampleRadius,
		.UpsampleMult = 1.f,
		.CurrentMipMult = 1.f
	};
	bloomCB->Update(cbData);

	//////////////////////////////////////////////////////////////////////////////

	std::array<ID3D11ShaderResourceView*, 2> srvs = { nullptr };
	auto cb = bloomCB->CB();
	ID3D11SamplerState* sampler = colorSampler.get();
	auto* vs = owner->GetFullscreenVS();

	// Set each destination before binding the source to avoid SRV/RTV aliasing.
	PostProcessingRaster::RasterPass pass(context);
	context->PSSetConstantBuffers(1, 1, &cb);
	context->PSSetSamplers(0, 1, &sampler);

	auto setMipTarget = [&](int mip) {
		pass.SetTargets({ texBloomMipRTVs[mip].get() }, (float)std::max(1u, texBloom->desc.Width >> mip), (float)std::max(1u, texBloom->desc.Height >> mip));
	};

	// Threshold
	{
		CS_GPU_PASS("PostProcessing::CODBloom::Threshold");
		setMipTarget(0);
		srvs.at(0) = inout_tex.srv;
		context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		pass.SetShaders(vs, thresholdPS.get());
		pass.Draw();
	}

	const int usedMips = static_cast<int>(std::min<size_t>(mipCount, settings.MipBlendFactor[s_BloomMips - 2] == 0.f && settings.MipBlendFactor[s_BloomMips - 3] == 1.f ? s_BloomMips - 1 : s_BloomMips));

	{
		// Downsample
		CS_GPU_PASS("PostProcessing::CODBloom::Downsample");
		pass.SetShaders(vs, downsampleFirstMipPS.get());
		for (int i = 0; i < usedMips - 1; i++) {
			if (i == 1)
				pass.SetShaders(vs, downsamplePS.get());

			setMipTarget(i + 1);

			srvs.fill(nullptr);
			srvs.at(1) = texBloomMipSRVs[i].get();
			context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			pass.Draw();
		}
	}

	{
		// upsample (ROP blend accumulates into the destination mip)
		CS_GPU_PASS("PostProcessing::CODBloom::Upsample");
		pass.SetShaders(vs, upsamplePS.get());
		for (int i = usedMips - 2; i >= 1; i--) {
			cbData.UpsampleMult = 1.f;
			if (i == usedMips - 2)
				cbData.UpsampleMult = settings.MipBlendFactor[i];
			cbData.CurrentMipMult = settings.MipBlendFactor[i - 1];
			bloomCB->Update(cbData);

			float blendFactor[4] = { cbData.CurrentMipMult, cbData.CurrentMipMult, cbData.CurrentMipMult, 0.f };
			pass.SetBlendState(upsampleBlendState.get(), blendFactor);

			setMipTarget(i);

			srvs.fill(nullptr);
			srvs.at(1) = texBloomMipSRVs[i + 1].get();
			context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			pass.Draw();
		}
	}

	// cleanup (RasterPass destructor restores the pipeline state)
	srvs.fill(nullptr);
	context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
	cb = nullptr;
	context->PSSetConstantBuffers(1, 1, &cb);
	sampler = nullptr;
	context->PSSetSamplers(0, 1, &sampler);

	// return
	inout_tex = { texBloom->resource.get(), texBloomMipSRVs[1].get() };

	outputReady = true;
}
