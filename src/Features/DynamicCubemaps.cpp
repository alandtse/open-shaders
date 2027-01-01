#include "DynamicCubemaps.h"

#include <DDSTextureLoader.h>
#include <DirectXTex.h>
#include <cassert>

#include "Deferred.h"
#include "EngineFixes/WaterReflectionCubemapFix.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Serialize.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.dynamic_cubemaps."

constexpr auto MIPLEVELS = 9;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	DynamicCubemaps::Settings,
	EnabledSSR,
	EnabledCreator);

std::vector<std::pair<std::string_view, std::string_view>> DynamicCubemaps::GetShaderDefineOptions()
{
	std::vector<std::pair<std::string_view, std::string_view>> result;
	if (settings.EnabledSSR) {
		result.push_back({ "ENABLESSR", "" });
	}

	return result;
}

void DynamicCubemaps::DrawSettings()
{
	recompileFlag |= Util::CheckboxFlag(T(TKEY("enable_ssr"), "Enable Screen Space Reflections"), settings.EnabledSSR);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_ssr_tooltip"), "Enable Screen Space Reflections on Water"));
	}
	if (globals::game::isVR)
		Util::UI::DrawSettingDiff(bootSnapshot, settings, &Settings::EnabledSSR);

	ImGui::SeparatorText(T(TKEY("dynamic_cubemap_creator"), "Dynamic Cubemap Creator"));
	ImGui::Text("%s", T(TKEY("creator_info"), "You must enable creator mode by adding the shader define CREATOR"));
	Util::CheckboxFlag(T(TKEY("enable_creator"), "Enable Creator"), settings.EnabledCreator);
	if (settings.EnabledCreator) {
		ImGui::ColorEdit3(T(TKEY("color"), "Color"), reinterpret_cast<float*>(&settings.CubemapColor));
		ImGui::SliderFloat(T(TKEY("roughness"), "Roughness"), &settings.CubemapColor.w, 0.0f, 1.0f, "%.2f");
		if (Util::Button(T(TKEY("export"), "Export"))) {
			auto device = globals::d3d::device;
			auto context = globals::d3d::context;

			D3D11_TEXTURE2D_DESC texDesc{};
			texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			texDesc.Height = 1;
			texDesc.Width = 1;
			texDesc.ArraySize = 6;
			texDesc.MipLevels = 1;
			texDesc.SampleDesc.Count = 1;
			texDesc.Usage = D3D11_USAGE_DEFAULT;
			texDesc.BindFlags = 0;
			texDesc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

			D3D11_SUBRESOURCE_DATA subresourceData[6];

			struct PixelData
			{
				uint8_t r, g, b, a;
			};

			static PixelData colorPixel{};

			colorPixel = { (uint8_t)((settings.CubemapColor.x * 255.0f) + 0.5f),
				(uint8_t)((settings.CubemapColor.y * 255.0f) + 0.5f),
				(uint8_t)((settings.CubemapColor.z * 255.0f) + 0.5f),
				std::min((uint8_t)254u, (uint8_t)((settings.CubemapColor.w * 255.0f) + 0.5f)) };

			static PixelData emptyPixel{};

			subresourceData[0].pSysMem = &colorPixel;
			subresourceData[0].SysMemPitch = sizeof(PixelData);
			subresourceData[0].SysMemSlicePitch = sizeof(PixelData);

			for (uint i = 1; i < 6; i++) {
				subresourceData[i].pSysMem = &emptyPixel;
				subresourceData[i].SysMemPitch = sizeof(PixelData);
				subresourceData[i].SysMemSlicePitch = sizeof(PixelData);
			}

			winrt::com_ptr<ID3D11Texture2D> tempTexture;
			DirectX::ScratchImage image;

			try {
				DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, subresourceData, tempTexture.put()));
				DX::ThrowIfFailed(CaptureTexture(device, context, tempTexture.get(), image));

				if (std::filesystem::create_directories(defaultDynamicCubeMapSavePath)) {
					logger::info("Missing DynamicCubeMap Creator directory created: {}", defaultDynamicCubeMapSavePath);
				}

				std::filesystem::path DynamicCubeMapSavePath = defaultDynamicCubeMapSavePath;
				std::filesystem::path filename(std::format("R{:03d}G{:03d}B{:03d}A{:03d}.dds", colorPixel.r, colorPixel.g, colorPixel.b, colorPixel.a));
				DynamicCubeMapSavePath /= filename;

				if (std::filesystem::exists(DynamicCubeMapSavePath)) {
					logger::info("DynamicCubeMap Creator file for {} already exists, skipping.", Util::PathHelpers::ToUtf8(filename));
				} else {
					DX::ThrowIfFailed(SaveToDDSFile(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DirectX::DDS_FLAGS::DDS_FLAGS_NONE, DynamicCubeMapSavePath.c_str()));
					logger::info("DynamicCubeMap Creator file for {} written", Util::PathHelpers::ToUtf8(filename));
				}

			} catch (const std::exception& e) {
				logger::error("Failed in DynamicCubeMap Creator file: {} {}", defaultDynamicCubeMapSavePath, e.what());
			}

			image.Release();
		}
	}
	if (globals::game::isVR) {
		ImGui::SeparatorText(T(TKEY("advanced_vr_settings"), "Advanced VR Settings"));
		Util::RenderImGuiSettingsTree(iniVRCubeMapSettings, "VR");
		Util::RenderImGuiSettingsTree(hiddenVRCubeMapSettings, "hiddenVR");
	}
}

void DynamicCubemaps::LoadSettings(json& o_json)
{
	const auto previousSSR = settings.EnabledSSR;
	settings = o_json;
	if (auto it = o_json.find("CubemapColor"); it != o_json.end() && it->is_array() && it->size() == 4) {
		auto& color = settings.CubemapColor;
		it->get_to(color);
		color.x = std::clamp(color.x, 0.0f, 1.0f);
		color.y = std::clamp(color.y, 0.0f, 1.0f);
		color.z = std::clamp(color.z, 0.0f, 1.0f);
		color.w = std::clamp(color.w, 0.0f, 1.0f);
	}
	if (globals::game::isVR) {
		Util::LoadGameSettings(iniVRCubeMapSettings);
	}
	recompileFlag |= bootSnapshot.IsLatched() && previousSSR != settings.EnabledSSR;
}

void DynamicCubemaps::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["CubemapColor"] = settings.CubemapColor;
	if (globals::game::isVR) {
		Util::SaveGameSettings(iniVRCubeMapSettings);
	}
}

void DynamicCubemaps::RestoreDefaultSettings()
{
	const auto previousSSR = settings.EnabledSSR;
	settings = {};
	if (globals::game::isVR) {
		Util::ResetGameSettingsToDefaults(iniVRCubeMapSettings);
		Util::ResetGameSettingsToDefaults(hiddenVRCubeMapSettings);
	}
	recompileFlag |= bootSnapshot.IsLatched() && previousSSR != settings.EnabledSSR;
}

void DynamicCubemaps::DataLoaded()
{
	if (globals::game::isVR) {
		// enable cubemap settings in VR
		Util::EnableBooleanSettings(iniVRCubeMapSettings, GetName());
		Util::EnableBooleanSettings(hiddenVRCubeMapSettings, GetName());
	}
}

void DynamicCubemaps::PostPostLoad()
{
	bootSnapshot.LatchIfNeeded(settings);
	if (globals::game::isVR && settings.EnabledSSR) {
		std::map<std::string, uintptr_t> earlyhiddenVRCubeMapSettings{
			{ "bScreenSpaceReflectionEnabled:Display", 0x1ED5BC0 },
		};
		for (const auto& settingPair : earlyhiddenVRCubeMapSettings) {
			const auto& settingName = settingPair.first;
			const auto address = REL::Offset{ settingPair.second }.address();
			bool* setting = reinterpret_cast<bool*>(address);
			if (!*setting) {
				logger::info("[PostPostLoad] Changing {} from {} to {} to support Dynamic Cubemaps", settingName, *setting, true);
				*setting = true;
			}
		}
	}
}

void DynamicCubemaps::OnSceneTransitionReset(bool opening)
{
	// On LoadingMenu close (new cell loaded) re-trigger the cubemap capture. Dispatched on the
	// render thread by State::DispatchSceneTransitions; resetCapture is consumed there too.
	if (!opening) {
		resetCapture[0] = true;
		resetCapture[1] = true;
	}
}

void DynamicCubemaps::ClearShaderCache()
{
	resetCapture[0] = resetCapture[1] = true;
	cubemapValid[0] = cubemapValid[1] = false;
	nextTask = NextTask::kCaptureInferAndIrradianceA;
	detectCaptureLightingCS.Reset();
	updateCubemapCS.Reset();
	updateCubemapReflectionsCS.Reset();
	updateCubemapFakeReflectionsCS.Reset();
	inferCubemapCS.Reset();
	inferCubemapReflectionsCS.Reset();
	inferCubemapFakeReflectionsCS.Reset();
	specularIrradianceCS.Reset();
	bc6hEncodeCS.Reset();
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderDetectLighting()
{
	return detectCaptureLightingCS.Get(L"Data\\Shaders\\DynamicCubemaps\\DetectCaptureLightingCS.hlsl", {}, "cs_5_0");
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdate()
{
	return updateCubemapCS.Get(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", {}, "cs_5_0");
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdateReflections()
{
	return updateCubemapReflectionsCS.Get(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", { { "REFLECTIONS", "" } }, "cs_5_0");
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdateFakeReflections()
{
	return updateCubemapFakeReflectionsCS.Get(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", { { "FAKEREFLECTIONS", "" } }, "cs_5_0");
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrence()
{
	return inferCubemapCS.Get(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", {}, "cs_5_0");
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrenceReflections()
{
	return inferCubemapReflectionsCS.Get(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", { { "REFLECTIONS", "" } }, "cs_5_0");
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrenceFakeReflections()
{
	return inferCubemapFakeReflectionsCS.Get(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", { { "FAKEREFLECTIONS", "" } }, "cs_5_0");
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderSpecularIrradiance()
{
	return specularIrradianceCS.Get(L"Data\\Shaders\\DynamicCubemaps\\SpecularIrradianceCS.hlsl", {}, "cs_5_0");
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderBC6HEncode()
{
	return bc6hEncodeCS.Get(L"Data\\Shaders\\DynamicCubemaps\\BC6HEncodeCS.hlsl", {}, "cs_5_0");
}

bool DynamicCubemaps::UpdateCubemapCapture(bool a_reflections)
{
	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	auto& main = renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]];

	ID3D11ShaderResourceView* srvs[2] = { Util::AsReal(depth.depthSRV), Util::AsReal(main.SRV) };
	context->CSSetShaderResources(0, 2, srvs);

	uint index = a_reflections ? 1 : 0;

	ID3D11UnorderedAccessView* uavs[4];
	if (a_reflections) {
		uavs[0] = envCaptureReflectionsTexture->uav.get();
		uavs[1] = envCaptureRawReflectionsTexture->uav.get();
		uavs[2] = envCapturePositionReflectionsTexture->uav.get();
	} else {
		uavs[0] = envCaptureTexture->uav.get();
		uavs[1] = envCaptureRawTexture->uav.get();
		uavs[2] = envCapturePositionTexture->uav.get();
	}

	uavs[3] = captureLightingState->UAV();
	context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);

	UpdateCubemapCB updateData{};

	updateData.CameraPreviousPosAdjust = cameraPreviousPosAdjust[index];
	updateData.CaptureIndex = index;
	updateData.CaptureDeltaTime = std::max(0.0f, globals::state->timer - previousCaptureTime[index]);
	updateData.ResetCapture = resetCapture[index];
	previousCaptureTime[index] = globals::state->timer;
	resetCapture[index] = false;

	auto eyePosition = Util::GetEyePosition(0);

	cameraPreviousPosAdjust[index] = float3{ eyePosition.x, eyePosition.y, eyePosition.z };

	updateCubemapCB->Update(updateData);

	ID3D11Buffer* buffer = updateCubemapCB->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);

	auto* shader = a_reflections ? (fakeReflections ? GetComputeShaderUpdateFakeReflections() : GetComputeShaderUpdateReflections()) : GetComputeShaderUpdate();
	auto* detectShader = GetComputeShaderDetectLighting();
	if (shader && detectShader) {
		context->CSSetShader(detectShader, nullptr, 0);
		{
			CS_GPU_PASS_SELECT(a_reflections, "DynamicCubemaps::DetectLightingReflections", "DynamicCubemaps::DetectLighting");
			context->Dispatch(1, 1, 1);
		}

		context->CSSetShader(shader, nullptr, 0);

		{
			CS_GPU_PASS_SELECT(a_reflections, "DynamicCubemaps::CaptureReflections", "DynamicCubemaps::Capture");
			context->Dispatch((uint32_t)std::ceil(envCaptureTexture->desc.Width / 8.0f), (uint32_t)std::ceil(envCaptureTexture->desc.Height / 8.0f), 6);
		}
	}

	uavs[0] = nullptr;
	uavs[1] = nullptr;
	uavs[2] = nullptr;
	uavs[3] = nullptr;
	context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);

	srvs[0] = nullptr;
	srvs[1] = nullptr;
	context->CSSetShaderResources(0, 2, srvs);

	buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &buffer);

	context->CSSetShader(nullptr, nullptr, 0);

	return shader && detectShader;
}

/**
 * @brief Infers local reflection information from captured cubemap data.
 *
 * @param a_reflections If true, infers from the reflections capture; otherwise from the base capture.
 */
bool DynamicCubemaps::Inferrence(bool a_reflections)
{
	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	// Infer local reflection information
	ID3D11UnorderedAccessView* uav = envInferredTexture->uav.get();

	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	{
		CS_GPU_PASS_SELECT(a_reflections, "DynamicCubemaps::CaptureMipsReflections", "DynamicCubemaps::CaptureMips");
		context->GenerateMips((a_reflections ? envCaptureReflectionsTexture : envCaptureTexture)->srv.get());
	}

	auto& cubemap = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];

	ID3D11ShaderResourceView* srvs[3] = { (a_reflections ? envCaptureReflectionsTexture : envCaptureTexture)->srv.get(), Util::AsReal(cubemap.SRV), defaultCubemap.get() };
	context->CSSetShaderResources(0, 3, srvs);

	auto* linearSampler = computeSampler.get();
	context->CSSetSamplers(0, 1, &linearSampler);

	auto* shader = a_reflections ? (fakeReflections ? GetComputeShaderInferrenceFakeReflections() : GetComputeShaderInferrenceReflections()) : GetComputeShaderInferrence();
	if (shader) {
		context->CSSetShader(shader, nullptr, 0);

		{
			CS_GPU_PASS_SELECT(a_reflections, "DynamicCubemaps::InferReflections", "DynamicCubemaps::Infer");
			context->Dispatch((uint32_t)std::ceil(envCaptureTexture->desc.Width / 8.0f), (uint32_t)std::ceil(envCaptureTexture->desc.Height / 8.0f), 6);
		}
	}

	srvs[0] = nullptr;
	srvs[1] = nullptr;
	srvs[2] = nullptr;
	context->CSSetShaderResources(0, 3, srvs);

	uav = nullptr;

	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	context->CSSetShader(nullptr, 0, 0);

	ID3D11SamplerState* sampler = nullptr;
	context->CSSetSamplers(0, 1, &sampler);

	return shader != nullptr;
}

/**
 * @brief Computes pre-filtered specular environment maps for a specified mip range.
 *
 * When `a_doSetup` is true, copies inferred cubemap faces and regenerates mipmaps before filtering.
 *
 * @param a_reflections If true, processes reflections texture; otherwise, base texture.
 * @param a_startLevel Starting mip level for filtering (inclusive).
 * @param a_endLevel Ending mip level for filtering (exclusive).
 * @param a_doSetup If true, performs face copying and mipmap generation before filtering.
 */
bool DynamicCubemaps::Irradiance(bool a_reflections, uint32_t a_startLevel, uint32_t a_endLevel, bool a_doSetup)
{
	auto context = globals::d3d::context;

	if (a_doSetup) {
		CS_GPU_PASS_SELECT(a_reflections, "DynamicCubemaps::PrepareIrradianceReflections", "DynamicCubemaps::PrepareIrradiance");
		for (uint face = 0; face < 6; face++) {
			uint srcSubresourceIndex = D3D11CalcSubresource(0, face, MIPLEVELS);
			context->CopySubresourceRegion(envFilteredTexture->resource.get(), D3D11CalcSubresource(0, face, MIPLEVELS), 0, 0, 0, envInferredTexture->resource.get(), srcSubresourceIndex, nullptr);
		}

		auto srv = envInferredTexture->srv.get();
		context->GenerateMips(srv);
	}

	// Compute pre-filtered specular environment map for the requested mip range.
	auto* shader = GetComputeShaderSpecularIrradiance();
	{
		auto srv = envInferredTexture->srv.get();
		context->CSSetShaderResources(0, 1, &srv);
		auto* sampler = computeSampler.get();
		context->CSSetSamplers(0, 1, &sampler);

		if (shader) {
			context->CSSetShader(shader, nullptr, 0);

			ID3D11Buffer* buffer = spmapCB->CB();
			context->CSSetConstantBuffers(0, 1, &buffer);

			float const delta_roughness = 1.0f / std::max(float(MIPLEVELS - 1), 1.0f);

			// Advance size to match a_startLevel.
			std::uint32_t size = std::max(envTexture->desc.Width, envTexture->desc.Height) / 2;
			for (uint32_t i = 1; i < a_startLevel; i++)
				size /= 2;

			// Suffix: A = level 1, BA = levels 2..N-1, BB = last level.
			const std::size_t suffix = (a_startLevel == 1) ? 0 : (a_endLevel == MIPLEVELS) ? 2 :
			                                                                                 1;
			CS_GPU_PASS_INDEXED((a_reflections ? 3 : 0) + suffix,
				"DynamicCubemaps::IrradianceA", "DynamicCubemaps::IrradianceBA", "DynamicCubemaps::IrradianceBB",
				"DynamicCubemaps::IrradianceReflectionsA", "DynamicCubemaps::IrradianceReflectionsBA", "DynamicCubemaps::IrradianceReflectionsBB");
			for (std::uint32_t level = a_startLevel; level < a_endLevel; level++, size /= 2) {
				const UINT numGroups = (UINT)std::max(1u, (size + 7u) / 8u);

				const SpecularMapFilterSettingsCB spmapConstants = { level * delta_roughness, {} };
				spmapCB->Update(spmapConstants);

				auto uav = uavArray[level - 1].get();

				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				context->Dispatch(numGroups, numGroups, 6);
			}
		}
	}

	ID3D11ShaderResourceView* nullSRV = { nullptr };
	ID3D11SamplerState* nullSampler = { nullptr };
	ID3D11Buffer* nullBuffer = { nullptr };
	ID3D11UnorderedAccessView* nullUAV = { nullptr };

	context->CSSetShaderResources(0, 1, &nullSRV);
	context->CSSetSamplers(0, 1, &nullSampler);
	context->CSSetShader(nullptr, 0, 0);
	context->CSSetConstantBuffers(0, 1, &nullBuffer);
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);

	return shader != nullptr;
}

bool DynamicCubemaps::CompressToBC6H(bool a_reflections)
{
	auto context = globals::d3d::context;

	auto shader = GetComputeShaderBC6HEncode();
	if (!shader) {
		if (!bc6hEncodeCS.Pending())
			logger::error("BC6HEncodeCS failed to compile; BC6H compression disabled");
		return false;
	}

	auto* srcSRV = envFilteredTextureArraySRV.get();

	context->CSSetShader(shader, nullptr, 0);
	context->CSSetShaderResources(0, 1, &srcSRV);

	ID3D11Buffer* cb = bc6hEncodeCB->CB();
	context->CSSetConstantBuffers(0, 1, &cb);

	std::uint32_t mipDim = std::max(envTexture->desc.Width, envTexture->desc.Height);

	{
		CS_GPU_PASS_SELECT(a_reflections, "DynamicCubemaps::BC6HReflections", "DynamicCubemaps::BC6H");
		for (std::uint32_t level = 0; level < bc6hMipLevels; ++level) {
			std::uint32_t srcWidth = std::max(1u, mipDim >> level);
			std::uint32_t srcHeight = std::max(1u, mipDim >> level);
			std::uint32_t blocksX = std::max(1u, srcWidth / 4);
			std::uint32_t blocksY = std::max(1u, srcHeight / 4);

			BC6HEncodeCB cbData{};
			cbData.TextureSizeInBlocksX = blocksX;
			cbData.TextureSizeInBlocksY = blocksY;
			cbData.MipLevel = level;
			bc6hEncodeCB->Update(cbData);

			auto* scratchUAV = bc6hScratchUAVs[level].get();
			context->CSSetUnorderedAccessViews(0, 1, &scratchUAV, nullptr);

			std::uint32_t dispatchX = std::max(1u, (blocksX + 7) / 8);
			std::uint32_t dispatchY = std::max(1u, (blocksY + 7) / 8);
			context->Dispatch(dispatchX, dispatchY, 6);
		}
	}

	{
		ID3D11ShaderResourceView* nullSRV = nullptr;
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->CSSetShaderResources(0, 1, &nullSRV);
		context->CSSetConstantBuffers(0, 1, &nullBuffer);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	{
		CS_GPU_PASS_SELECT(a_reflections, "DynamicCubemaps::PublishReflections", "DynamicCubemaps::Publish");
		auto& dst = a_reflections ? envReflectionsTextureBC6H : envTextureBC6H;
		for (std::uint32_t level = 0; level < bc6hMipLevels; ++level) {
			for (std::uint32_t face = 0; face < 6; ++face) {
				const bool tail = level >= bc6hScratchMipLevels;
				ID3D11Resource* src = tail ? bc6hTailScratchTexture->resource.get() : bc6hScratchTexture->resource.get();
				UINT srcSubresource = tail ? D3D11CalcSubresource(0, (level - bc6hScratchMipLevels) * 6 + face, 1) : D3D11CalcSubresource(level, face, bc6hScratchMipLevels);
				context->CopySubresourceRegion(dst->resource.get(), D3D11CalcSubresource(level, face, bc6hMipLevels), 0, 0, 0, src, srcSubresource, nullptr);
			}
		}
		context->CopyResource((a_reflections ? envReflectionsTexture : envTexture)->resource.get(), envFilteredTexture->resource.get());
		cubemapValid[a_reflections ? 1 : 0] = true;
	}

	return true;
}

/**
 * @brief Advances the cubemap update pipeline state machine by one task.
 *
 * Executes the next step in a multi-frame sequence that captures, infers, filters,
 * and compresses environment cubemaps. Resets capture when game time jumps
 * significantly and recompiles shaders if needed. Processes either the base or
 * reflection variant depending on the current task.
 */
void DynamicCubemaps::UpdateCubemap()
{
	ZoneScoped;
	CS_GPU_PASS("DynamicCubemaps::UpdateCubemap");

	auto context = globals::d3d::context;
	globals::state->BindSharedDataCS(context);

	// Reset capture when game time jumps (wait menu, timescale changes, console commands)
	if (auto calendar = globals::game::calendar) {
		float currentHoursPassed = calendar->GetHoursPassed();
		float hoursPassedDiff = std::abs(currentHoursPassed - previousHoursPassed);
		previousHoursPassed = currentHoursPassed;

		if (hoursPassedDiff >= 0.01f) {  // ~36 seconds game time
			resetCapture[0] = true;
			resetCapture[1] = true;
		}
	}

	if (recompileFlag) {
		logger::debug("Recompiling for Dynamic Cubemaps");
		auto shaderCache = globals::shaderCache;
		if (!shaderCache->Clear("Data//Shaders//ISReflectionsRayTracing.hlsl"))
			// if can't find specific hlsl file cache, clear all image space files
			shaderCache->Clear(RE::BSShader::Types::ImageSpace);
		recompileFlag = false;
	}

	static constexpr uint32_t kIrradianceSplit = 2;
	static constexpr uint32_t kIrradianceSplitB = MIPLEVELS - 1;

	// A stage's LazyShader can be permanently unavailable after a failed compile.
	// Don't advance nextTask past a stage that couldn't dispatch -- retry the same
	// stage next cycle rather than feeding a later stage stale or uninitialized
	// input from the skipped one.
	switch (nextTask) {
	case NextTask::kCaptureInferAndIrradianceA:
		if (UpdateCubemapCapture(false) && Inferrence(false) && Irradiance(false, 1, kIrradianceSplit, /*doSetup=*/true))
			nextTask = NextTask::kIrradianceBA;
		break;

	case NextTask::kIrradianceBA:
		if (Irradiance(false, kIrradianceSplit, kIrradianceSplitB, /*doSetup=*/false))
			nextTask = NextTask::kIrradianceBBAndBC6H;
		break;

	case NextTask::kIrradianceBBAndBC6H:
		if (Irradiance(false, kIrradianceSplitB, MIPLEVELS, /*doSetup=*/false) && CompressToBC6H(false))
			nextTask = activeReflections ? NextTask::kCaptureInferAndIrradianceA2 : NextTask::kCaptureInferAndIrradianceA;
		break;

	case NextTask::kCaptureInferAndIrradianceA2:
		if (UpdateCubemapCapture(true) && Inferrence(true) && Irradiance(true, 1, kIrradianceSplit, /*doSetup=*/true))
			nextTask = NextTask::kIrradianceBA2;
		break;

	case NextTask::kIrradianceBA2:
		if (Irradiance(true, kIrradianceSplit, kIrradianceSplitB, /*doSetup=*/false))
			nextTask = NextTask::kIrradianceBBAndBC6H2;
		break;

	case NextTask::kIrradianceBBAndBC6H2:
		if (Irradiance(true, kIrradianceSplitB, MIPLEVELS, /*doSetup=*/false) && CompressToBC6H(true))
			nextTask = NextTask::kCaptureInferAndIrradianceA;
		break;
	}
}

void DynamicCubemaps::PostDeferred()
{
	auto context = globals::d3d::context;

	ID3D11ShaderResourceView* views[2] = {
		cubemapValid[activeReflections ? 1 : 0] ? (activeReflections ? envReflectionsTextureBC6H : envTextureBC6H)->srv.get() : nullptr,
		cubemapValid[0] ? envTextureBC6H->srv.get() : nullptr
	};
	context->PSSetShaderResources(30, 2, views);
}

void DynamicCubemaps::SetupResources()
{
	GetComputeShaderDetectLighting();
	GetComputeShaderUpdate();
	GetComputeShaderUpdateReflections();
	GetComputeShaderInferrence();
	GetComputeShaderInferrenceReflections();
	GetComputeShaderSpecularIrradiance();
	GetComputeShaderBC6HEncode();

	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	{
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, computeSampler.put()));
		Util::SetResourceName(computeSampler.get(), "DynamicCubemaps::ComputeSampler");
	}

	auto& cubemap = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];

	{
		D3D11_TEXTURE2D_DESC texDesc;
		cubemap.texture->GetDesc(Util::AsW32(&texDesc));
		assert(texDesc.Width == (1u << (MIPLEVELS - 1)));

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		cubemap.SRV->GetDesc(Util::AsW32(&srvDesc));

		texDesc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;

		// Create additional resources

		texDesc.MipLevels = MIPLEVELS;
		texDesc.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
		texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		srvDesc.Format = texDesc.Format;
		srvDesc.TextureCube.MipLevels = MIPLEVELS;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = texDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uavDesc.Texture2DArray.MipSlice = 0;
		uavDesc.Texture2DArray.FirstArraySlice = 0;
		uavDesc.Texture2DArray.ArraySize = texDesc.ArraySize;

		envCaptureTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvCapture");
		envCaptureTexture->CreateSRV(srvDesc);
		envCaptureTexture->CreateUAV(uavDesc);

		envCaptureRawTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvCaptureRaw");
		envCaptureRawTexture->CreateSRV(srvDesc);
		envCaptureRawTexture->CreateUAV(uavDesc);

		envCapturePositionTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvCapturePosition");
		envCapturePositionTexture->CreateSRV(srvDesc);
		envCapturePositionTexture->CreateUAV(uavDesc);

		envCaptureReflectionsTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvCaptureReflections");
		envCaptureReflectionsTexture->CreateSRV(srvDesc);
		envCaptureReflectionsTexture->CreateUAV(uavDesc);

		envCaptureRawReflectionsTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvCaptureRawReflections");
		envCaptureRawReflectionsTexture->CreateSRV(srvDesc);
		envCaptureRawReflectionsTexture->CreateUAV(uavDesc);

		envCapturePositionReflectionsTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvCapturePositionReflections");
		envCapturePositionReflectionsTexture->CreateSRV(srvDesc);
		envCapturePositionReflectionsTexture->CreateUAV(uavDesc);

		texDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		srvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;

		envTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::Env");
		envTexture->CreateSRV(srvDesc);
		envTexture->CreateUAV(uavDesc);

		envReflectionsTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvReflections");
		envReflectionsTexture->CreateSRV(srvDesc);
		envReflectionsTexture->CreateUAV(uavDesc);

		envFilteredTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvFiltered");
		envFilteredTexture->CreateSRV(srvDesc);
		envFilteredTexture->CreateUAV(uavDesc);

		const float clear[4]{};
		for (auto* texture : { envTexture.get(), envReflectionsTexture.get() }) {
			globals::d3d::context->ClearUnorderedAccessViewFloat(texture->uav.get(), clear);
			globals::d3d::context->GenerateMips(texture->srv.get());
		}

		// Texture2DArray SRVs used by BC6H encoder (Load() requires array dimension, not TextureCube)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC arraySRVDesc = {};
			arraySRVDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
			arraySRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			arraySRVDesc.Texture2DArray.FirstArraySlice = 0;
			arraySRVDesc.Texture2DArray.ArraySize = 6;
			arraySRVDesc.Texture2DArray.MostDetailedMip = 0;
			arraySRVDesc.Texture2DArray.MipLevels = MIPLEVELS;
			DX::ThrowIfFailed(device->CreateShaderResourceView(envFilteredTexture->resource.get(), &arraySRVDesc, envFilteredTextureArraySRV.put()));
			Util::SetResourceName(envFilteredTextureArraySRV.get(), "DynamicCubemaps::EnvFiltered ArraySRV");
		}

		envInferredTexture = eastl::make_unique<Texture2D>(texDesc, "DynamicCubemaps::EnvInferred");
		envInferredTexture->CreateSRV(srvDesc);
		envInferredTexture->CreateUAV(uavDesc);

		// BC6H scratch: R32G32B32A32_UINT at quarter-resolution, 6-face array.
		// Encoded directly into here via UAV, then copied per subresource to the BC6H texture.
		// Mips below 4x4 still take one block each, so they are encoded into a 1x1 tail array.
		{
			std::uint32_t scratchBase = std::max(1u, texDesc.Width / 4);
			bc6hMipLevels = std::min<std::uint32_t>(MIPLEVELS, static_cast<std::uint32_t>(std::size(bc6hScratchUAVs)));
			bc6hScratchMipLevels = 0;
			for (std::uint32_t d = scratchBase; d > 0; d >>= 1)
				++bc6hScratchMipLevels;
			bc6hScratchMipLevels = std::min(bc6hScratchMipLevels, bc6hMipLevels);

			D3D11_TEXTURE2D_DESC scratchDesc = {};
			scratchDesc.Width = scratchBase;
			scratchDesc.Height = std::max(1u, texDesc.Height / 4);
			scratchDesc.MipLevels = bc6hScratchMipLevels;
			scratchDesc.ArraySize = 6;
			scratchDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			scratchDesc.SampleDesc.Count = 1;
			scratchDesc.Usage = D3D11_USAGE_DEFAULT;
			scratchDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			scratchDesc.MiscFlags = 0;
			bc6hScratchTexture = eastl::make_unique<Texture2D>(scratchDesc, "DynamicCubemaps::BC6HScratch");

			D3D11_UNORDERED_ACCESS_VIEW_DESC scratchUAVDesc = {};
			scratchUAVDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			scratchUAVDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			scratchUAVDesc.Texture2DArray.FirstArraySlice = 0;
			scratchUAVDesc.Texture2DArray.ArraySize = 6;
			for (std::uint32_t level = 0; level < bc6hScratchMipLevels; ++level) {
				scratchUAVDesc.Texture2DArray.MipSlice = level;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(bc6hScratchTexture->resource.get(), &scratchUAVDesc, bc6hScratchUAVs[level].put()));
				Util::SetResourceName(bc6hScratchUAVs[level].get(), "DynamicCubemaps::BC6HScratch UAV mip%u", level);
			}

			if (bc6hMipLevels > bc6hScratchMipLevels) {
				D3D11_TEXTURE2D_DESC tailDesc = scratchDesc;
				tailDesc.Width = 1;
				tailDesc.Height = 1;
				tailDesc.MipLevels = 1;
				tailDesc.ArraySize = 6 * (bc6hMipLevels - bc6hScratchMipLevels);
				bc6hTailScratchTexture = eastl::make_unique<Texture2D>(tailDesc, "DynamicCubemaps::BC6HTailScratch");

				scratchUAVDesc.Texture2DArray.MipSlice = 0;
				for (std::uint32_t level = bc6hScratchMipLevels; level < bc6hMipLevels; ++level) {
					scratchUAVDesc.Texture2DArray.FirstArraySlice = 6 * (level - bc6hScratchMipLevels);
					DX::ThrowIfFailed(device->CreateUnorderedAccessView(bc6hTailScratchTexture->resource.get(), &scratchUAVDesc, bc6hScratchUAVs[level].put()));
					Util::SetResourceName(bc6hScratchUAVs[level].get(), "DynamicCubemaps::BC6HTailScratch UAV mip%u", level);
				}
			}
		}

		// BC6H compressed cubemap textures (shader-read-only).
		{
			D3D11_TEXTURE2D_DESC bc6hDesc = {};
			bc6hDesc.Width = texDesc.Width;
			bc6hDesc.Height = texDesc.Height;
			bc6hDesc.MipLevels = bc6hMipLevels;
			bc6hDesc.ArraySize = 6;
			bc6hDesc.Format = DXGI_FORMAT_BC6H_UF16;
			bc6hDesc.SampleDesc.Count = 1;
			bc6hDesc.Usage = D3D11_USAGE_DEFAULT;
			bc6hDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bc6hDesc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

			D3D11_SHADER_RESOURCE_VIEW_DESC bc6hSRVDesc = {};
			bc6hSRVDesc.Format = DXGI_FORMAT_BC6H_UF16;
			bc6hSRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			bc6hSRVDesc.TextureCube.MostDetailedMip = 0;
			bc6hSRVDesc.TextureCube.MipLevels = bc6hMipLevels;

			envTextureBC6H = eastl::make_unique<Texture2D>(bc6hDesc, "DynamicCubemaps::EnvTextureBC6H");
			envTextureBC6H->CreateSRV(bc6hSRVDesc);

			envReflectionsTextureBC6H = eastl::make_unique<Texture2D>(bc6hDesc, "DynamicCubemaps::EnvReflectionsBC6H");
			envReflectionsTextureBC6H->CreateSRV(bc6hSRVDesc);
		}

		updateCubemapCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<UpdateCubemapCB>(), "DynamicCubemaps::UpdateCubemapCB");
		captureLightingState = std::make_unique<StructuredBuffer>(StructuredBufferDesc<CaptureLightingState>(uint64_t(1), true, false), 1, "DynamicCubemaps::CaptureLightingState");
		captureLightingState->CreateUAV();
		const UINT clearState[4]{};
		globals::d3d::context->ClearUnorderedAccessViewUint(captureLightingState->UAV(), clearState);
	}

	{
		bc6hEncodeCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<BC6HEncodeCB>(), "DynamicCubemaps::BC6HEncodeCB");
	}

	{
		spmapCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<SpecularMapFilterSettingsCB>(), "DynamicCubemaps::SpmapCB");
	}

	{
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = envFilteredTexture->desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;

		uavDesc.Texture2DArray.FirstArraySlice = 0;
		uavDesc.Texture2DArray.ArraySize = envTexture->desc.ArraySize;

		for (std::uint32_t level = 1; level < MIPLEVELS; ++level) {
			uavDesc.Texture2DArray.MipSlice = level;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(envFilteredTexture->resource.get(), &uavDesc, uavArray[level - 1].put()));
			Util::SetResourceName(uavArray[level - 1].get(), "DynamicCubemaps::EnvFiltered UAV mip%u", level);
		}
	}

	{
		winrt::com_ptr<ID3D11Resource> defaultCubemapResource;
		DirectX::CreateDDSTextureFromFile(device, L"Data\\Shaders\\DynamicCubemaps\\defaultcubemap.dds", defaultCubemapResource.put(), defaultCubemap.put());
		Util::SetResourceName(defaultCubemapResource.get(), "DynamicCubemaps::DefaultCubemap");
		Util::SetResourceName(defaultCubemap.get(), "DynamicCubemaps::DefaultCubemap SRV");
	}
}

void DynamicCubemaps::Reset()
{
	activeReflections = globals::state->activeReflections || (WaterReflectionCubemapFix::HasExteriorCapture() && !Util::IsInterior());

	if (globals::game::sky)
		fakeReflections = activeReflections && globals::game::sky->flags.any(RE::Sky::Flags::kHideSky);
	else
		fakeReflections = false;

	if (!activeReflections && !Util::IsInterior()) {
		activeReflections = true;
		fakeReflections = true;
	}
}
#undef I18N_KEY_PREFIX
