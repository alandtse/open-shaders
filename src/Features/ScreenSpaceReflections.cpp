#include "ScreenSpaceReflections.h"
#include "NRD/RenderContext.h"
#include "VR/NRDStereo.h"

#include "Deferred.h"
#include "DynamicCubemaps.h"
#include "Effects11.h"
#include "Effects11/SettingManager.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "IBL.h"
#include "NRD.h"
#include "Skylighting.h"
#include "State.h"
#include "Upscaling.h"
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/MathUtils.h"

#define I18N_KEY_PREFIX "feature.screen_space_reflections."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceReflections::Settings,
	Enabled,
	HalfRes,
	SpecularMult,
	MaxTraceRoughness,
	SpecMaxSteps,
	SpecThickness,
	NormalBias,
	BRDFBias,
	OcclusionStrength,
	UseDynamicCubemapsAsFallback,
	SpecCubemapMult,
	HitDistA,
	HitDistB,
	HitDistC,
	EnableREBLUR,
	Reblur,
	SpecularPrepassBlurRadius,
	UsePrepassOnlyForSpecularMotionEstimation,
	E11AmountScale)

////////////////////////////////////////////////////////////////////////////////////

void ScreenSpaceReflections::RestoreDefaultSettings()
{
	const bool wasEnabled = settings.Enabled;
	settings = {};
	if (globals::game::isVR)
		settings.Enabled = false;
	userSettings = settings;
	appliedE11Overlay = GetE11Overlay();
	if (appliedE11Overlay.active) {
		settings.Enabled = appliedE11Overlay.enabled;
		settings.SpecularMult = appliedE11Overlay.specularMult;
	}
	recompileFlag = true;
	QueueHistoryReset();
	resetReblurHistory = true;
	outputReady = false;
	denoisedThisFrame = false;
	// The runtime toggle changes output availability, not the deferred shader permutation.
	if (settings.Enabled != wasEnabled)
		queuedEnabledChange = true;
}

void ScreenSpaceReflections::DrawSettings()
{
	static bool showAdvanced;
	const auto syncUserSettings = SKSE::stl::scope_exit([this]() noexcept {
		Settings edited = settings;
		if (appliedE11Overlay.active) {
			edited.Enabled = userSettings.Enabled;
			edited.SpecularMult = userSettings.SpecularMult;
		}
		userSettings = edited;
	});
	const bool e11Managed = appliedE11Overlay.active;

	if (resourceFailure)
		ImGui::TextWrapped("%s", T(TKEY("resource_allocation_failed"), "SSR GPU resource allocation failed; see CommunityShaders.log."));
	else if (reblurInitAttempted && !nrdReblurSpecular.IsValid())
		ImGui::TextWrapped("%s", T(TKEY("reblur_unavailable"), "REBLUR unavailable; using full-resolution tracing."));
	if (!ShadersOK())
		Util::Text::Error("%s", T(TKEY("compute_shaders_failed_to_compile"), "Compute shaders failed to compile!"));
	if (e11Managed)
		Util::Text::WrappedInfo("%s", T(TKEY("e11_managed"), "The active Effects 11 preset drives Enabled and Specular Multiplier from its [EFFECT] EnableReflection and [REFLECTION] Amount. Hand SSR back on its scene page to use your own values."));
	if (!globals::features::dynamicCubemaps.loaded)
		Util::Text::WrappedWarning("%s", T(TKEY("requires_dynamic_cubemaps"), "Requires Dynamic Cubemaps. Reflections are composited into the cubemap specular, so without it nothing is traced."));

	ImGui::SeparatorText(T(TKEY("toggles"), "Toggles"));

	ImGui::Checkbox(T(TKEY("show_advanced_options"), "Show Advanced Options"), &showAdvanced);

	{
		auto managedGuard = Util::DisableGuard(e11Managed);
		if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled)) {
			queuedEnabledChange = true;
			QueueHistoryReset();
		}
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable screen-space reflections. When disabled, the deferred composite falls back to cubemap-only reflections."));
	}

	{
		auto enabledGuard = Util::DisableGuard(!settings.Enabled);

		{
			auto halfResGuard = Util::DisableGuard(!settings.EnableREBLUR);
			if (ImGui::Checkbox(T(TKEY("half_resolution_checkerboard"), "Half Resolution (Checkerboard)"), &settings.HalfRes)) {
				recompileFlag = true;
				resetReblurHistory = true;
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("half_resolution_checkerboard_tooltip"), "Trace half the columns in a checkerboard pattern. NRD reconstructs the missing pixels."));
		}
	}

	ImGui::SeparatorText(T(TKEY("visual"), "Visual"));

	{
		auto visualGuard = Util::DisableGuard(!settings.Enabled);
		{
			auto managedGuard = Util::DisableGuard(e11Managed);
			ImGui::SliderFloat(T(TKEY("specular_multiplier"), "Specular Multiplier"), &settings.SpecularMult, 0.0f, 5.0f, "%.2f");
		}
		if (ImGui::SliderFloat(T(TKEY("max_trace_roughness"), "Max Trace Roughness"), &settings.MaxTraceRoughness, 0.0f, 1.0f, "%.2f"))
			resetReblurHistory = true;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("max_trace_roughness_tooltip"), "Rougher surfaces skip the screen trace and use the cubemap reflection. Rough rays on grass, rock and dirt are mostly noise; lower this to trace only glossy surfaces."));
		}
		ImGui::Checkbox(T(TKEY("use_dynamic_cubemaps_as_fallback"), "Use Dynamic Cubemaps as Fallback"), &settings.UseDynamicCubemapsAsFallback);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("use_dynamic_cubemaps_as_fallback_tooltip"), "When ray marching misses, fall back to dynamic cubemaps for reflections."));
		}
		{
			auto cubemapGuard = Util::DisableGuard(!settings.UseDynamicCubemapsAsFallback);
			ImGui::SliderFloat(T(TKEY("specular_cubemap_multiplier"), "Specular Cubemap Multiplier"), &settings.SpecCubemapMult, 0.0f, 5.0f, "%.2f");
		}

		if (showAdvanced) {
			ImGui::Separator();
			ImGui::SliderInt(T(TKEY("max_steps"), "Max Steps"), (int*)&settings.SpecMaxSteps, 1, 256, "%d", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.SpecThickness, 0.0f, 50.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("normal_bias"), "Normal Bias"), &settings.NormalBias, 0.0f, 1.0f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("normal_bias_tooltip"), "Push ray origin along surface normal to avoid self-intersection artifacts."));
			}
			ImGui::SliderFloat(T(TKEY("brdf_bias"), "BRDF Bias"), &settings.BRDFBias, 0.0f, 1.0f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("brdf_bias_tooltip"), "Higher values reduce noise but make reflections more glossy."));
			}
			ImGui::SliderFloat(T(TKEY("occlusion_strength"), "Occlusion Strength"), &settings.OcclusionStrength, 0.0f, 1.0f, "%.2f");

			ImGui::SeparatorText(T(TKEY("nrd_hit_distance_parameters"), "NRD Hit Distance Parameters"));
			bool hitDistanceChanged = false;
			hitDistanceChanged |= ImGui::SliderFloat(T(TKEY("hit_dist_a"), "Hit Dist A"), &settings.HitDistA, 1.0f, 1000.0f, "%.1f");
			hitDistanceChanged |= ImGui::SliderFloat(T(TKEY("hit_dist_b"), "Hit Dist B"), &settings.HitDistB, 0.0f, 1.0f, "%.3f");
			hitDistanceChanged |= ImGui::SliderFloat(T(TKEY("hit_dist_c"), "Hit Dist C"), &settings.HitDistC, 1.0f, 200.0f, "%.1f");
			resetReblurHistory |= hitDistanceChanged;
		}
	}

	ImGui::SeparatorText(T(TKEY("reblur_denoiser"), "REBLUR Denoiser"));

	{
		auto denoiseGuard = Util::DisableGuard(!settings.Enabled);

		if (ImGui::Checkbox(T(TKEY("enable_reblur"), "Enable REBLUR"), &settings.EnableREBLUR)) {
			if (!settings.EnableREBLUR && settings.HalfRes) {
				settings.HalfRes = false;
				recompileFlag = true;
			}
			resetReblurHistory = true;
		}

		if (settings.EnableREBLUR) {
			resetReblurHistory |= globals::features::nrd.DrawReblurSettings(settings.Reblur, showAdvanced, "ssr_reblur");
			if (showAdvanced) {
				resetReblurHistory |= ImGui::SliderFloat(T(TKEY("specular_prepass_blur_radius"), "Specular Pre-pass Radius"), &settings.SpecularPrepassBlurRadius, 0.0f, 75.0f, "%.1f px");
				resetReblurHistory |= ImGui::Checkbox(T(TKEY("specular_prepass_motion_only"), "Use Pre-pass Only for Motion Estimation"), &settings.UsePrepassOnlyForSpecularMotionEstimation);
			}
		}
	}

#if defined(ENABLE_EFFECTS11)
	if (globals::features::effects11.loaded) {
		ImGui::SeparatorText(T(TKEY("e11_calibration"), "Effects 11 Presets"));
		ImGui::SliderFloat(T(TKEY("e11_amount_scale"), "Preset Reflection Scale"), &settings.E11AmountScale, 0.0f, 4.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_amount_scale_tooltip"), "Specular Multiplier is the preset's [REFLECTION] Amount times this."));
	}
#endif
}

void ScreenSpaceReflections::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	if (settings.EnableREBLUR) {
		auto denoiseGuard = Util::DisableGuard(!settings.Enabled);
		if (globals::features::nrd.DrawReblurDebugSettings(settings.Reblur, "ssr_reblur")) {
			userSettings.Reblur = settings.Reblur;
			resetReblurHistory = true;
			QueueHistoryReset();
		}
	}

	if (ImGui::TreeNode(T(TKEY("buffer_viewer"), "Buffer Viewer"))) {
		static float debugRescale = .3f;
		ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);

		const auto drawBuffers = [](const ScreenSpaceReflections& buffers) {
			BUFFER_VIEWER_NODE_TITLE(buffers.texHiZDepth, "texHiZDepth", debugRescale)
			BUFFER_VIEWER_NODE_TITLE(buffers.texNRDSpecInput, "texNRDSpecInput", debugRescale)
			BUFFER_VIEWER_NODE_TITLE(buffers.texNRDSpecOutput, "texNRDSpecOutput", debugRescale)
			if (auto validation = buffers.settings.Reblur.EnableValidation ? buffers.nrdReblurSpecular.GetValidationSRV() : nullptr) {
				if (ImGui::TreeNode(T(TKEY("nrd_validation"), "NRD Validation"))) {
					ImGui::Image(validation, { buffers.nrdReblurSpecular.GetWidth() * debugRescale, buffers.nrdReblurSpecular.GetHeight() * debugRescale });
					ImGui::TreePop();
				}
			}
		};

		if (!globals::game::isVR) {
			drawBuffers(*this);
		} else {
			if (ImGui::TreeNode(T("feature.nrd.left_eye", "Left eye"))) {
				drawBuffers(*this);
				ImGui::TreePop();
			}
			if (ImGui::TreeNode(T("feature.nrd.right_eye", "Right eye"))) {
				if (const auto* right = NRDStereo::RightSSRDebug())
					drawBuffers(*right);
				else
					ImGui::TextUnformatted(T("feature.nrd.eye_buffers_unavailable", "Right-eye buffers are not allocated yet."));
				ImGui::TreePop();
			}
		}

		ImGui::TreePop();
	}
}

#undef I18N_KEY_PREFIX

namespace
{
	void ClampSetting(float& a_value, float a_min, float a_max, float a_default)
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}
}

void ScreenSpaceReflections::LoadSettings(json& o_json)
{
	const auto previous = settings;
	const Settings defaults{};
	// Clamp in the JSON numeric domain before the unsigned settings conversion.
	json validated = o_json;
	if (auto it = validated.find("SpecMaxSteps"); it != validated.end()) {
		if (it->is_number()) {
			const double steps = it->get<double>();
			*it = std::isfinite(steps) ? static_cast<uint32_t>(std::clamp(steps, 1.0, 256.0)) : defaults.SpecMaxSteps;
		} else {
			*it = defaults.SpecMaxSteps;
		}
	}
	settings = validated;
	if (globals::game::isVR && !o_json.contains("Enabled"))
		settings.Enabled = false;
	settings.SpecMaxSteps = std::clamp(settings.SpecMaxSteps, 1u, 256u);
	ClampSetting(settings.SpecularMult, 0.0f, 5.0f, defaults.SpecularMult);
	ClampSetting(settings.MaxTraceRoughness, 0.0f, 1.0f, defaults.MaxTraceRoughness);
	ClampSetting(settings.SpecCubemapMult, 0.0f, 5.0f, defaults.SpecCubemapMult);
	ClampSetting(settings.SpecThickness, 0.0f, 50.0f, defaults.SpecThickness);
	ClampSetting(settings.NormalBias, 0.0f, 1.0f, defaults.NormalBias);
	ClampSetting(settings.BRDFBias, 0.0f, 1.0f, defaults.BRDFBias);
	ClampSetting(settings.OcclusionStrength, 0.0f, 1.0f, defaults.OcclusionStrength);
	ClampSetting(settings.HitDistA, 1.0f, 1000.0f, defaults.HitDistA);
	ClampSetting(settings.HitDistB, 0.0f, 1.0f, defaults.HitDistB);
	ClampSetting(settings.HitDistC, 1.0f, 200.0f, defaults.HitDistC);
	ClampSetting(settings.SpecularPrepassBlurRadius, 0.0f, 75.0f, defaults.SpecularPrepassBlurRadius);
	ClampSetting(settings.E11AmountScale, 0.0f, 4.0f, defaults.E11AmountScale);
	if (!settings.EnableREBLUR)
		settings.HalfRes = false;
	userSettings = settings;
	appliedE11Overlay = GetE11Overlay();
	if (appliedE11Overlay.active) {
		settings.Enabled = appliedE11Overlay.enabled;
		settings.SpecularMult = appliedE11Overlay.specularMult;
	}
	recompileFlag = recompileFlag || settings.HalfRes != previous.HalfRes;
	if (recompileFlag ||
		settings.Enabled != previous.Enabled ||
		settings.EnableREBLUR != previous.EnableREBLUR ||
		settings.MaxTraceRoughness != previous.MaxTraceRoughness ||
		settings.SpecMaxSteps != previous.SpecMaxSteps ||
		settings.HitDistA != previous.HitDistA ||
		settings.HitDistB != previous.HitDistB ||
		settings.HitDistC != previous.HitDistC ||
		settings.UseDynamicCubemapsAsFallback != previous.UseDynamicCubemapsAsFallback) {
		resetReblurHistory = true;
		QueueHistoryReset();
	}
	outputReady = false;
}

void ScreenSpaceReflections::SaveSettings(json& o_json)
{
	o_json = userSettings;
}

bool ScreenSpaceReflections::IsManagedByE11() const
{
#if defined(ENABLE_EFFECTS11)
	const auto& effects11 = globals::features::effects11;
	return effects11.IsActive() && effects11.OwnsFeature(E11Handoff::Feature::SSR);
#else
	return false;
#endif
}

ScreenSpaceReflections::E11Overlay ScreenSpaceReflections::GetE11Overlay() const
{
	E11Overlay overlay;
	if (!IsManagedByE11())
		return overlay;
#if defined(ENABLE_EFFECTS11)
	auto& settingManager = SettingManager::GetSingleton();
	const bool interior = Util::IsInterior();
	overlay.active = true;
	overlay.enabled = settingManager.GetValue<bool>("EnableReflection", "EFFECT") &&
	                  (!interior || settingManager.GetValue<bool>("EnableInterior", "REFLECTION"));
	const float amount = settingManager.GetValue<float>(interior ? "AmountInterior" : "Amount", "REFLECTION");
	const float specularMult = amount * userSettings.E11AmountScale;
	overlay.specularMult = std::isfinite(specularMult) ? std::clamp(specularMult, 0.0f, 5.0f) : 1.0f;
#endif
	return overlay;
}

void ScreenSpaceReflections::RefreshE11Overlay()
{
	if (GetE11Overlay() == appliedE11Overlay)
		return;
	json document = userSettings;
	LoadSettings(document);
}

void ScreenSpaceReflections::SetupResources()
{
	auto device = globals::d3d::device;
	ReleaseTraceResources();
	resetReblurHistory = true;
	outputReady = false;
	ssrCB.reset();
	linearClampSampler = nullptr;
	pointClampSampler = nullptr;

	try {
		logger::debug("ScreenSpaceReflections: creating buffers");
		ssrCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<SSRCB>(), "SSR::CB");

		logger::debug("ScreenSpaceReflections: creating samplers");
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
		Util::SetResourceName(linearClampSampler.get(), "SSR::LinearClampSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, pointClampSampler.put()));
		Util::SetResourceName(pointClampSampler.get(), "SSR::PointClampSampler");
		CompileComputeShaders();
	} catch (const std::exception& e) {
		logger::error("[SSR] Setup failed: {}", e.what());
		ssrCB.reset();
		linearClampSampler = nullptr;
		pointClampSampler = nullptr;
		ReleaseTraceResources();
	}
}

void ScreenSpaceReflections::ReleaseTraceResources()
{
	outputReady = false;
	nrdReblurSpecular.Shutdown();
	texNRDSpecInput.reset();
	texNRDSpecOutput.reset();
	for (auto& srv : hiZDepthSRVs) srv = nullptr;
	for (auto& uav : hiZDepthUAVs) uav = nullptr;
	texHiZDepth.reset();
	for (auto& uav : colorPyramidUAVs) uav = nullptr;
	texColorPyramid.reset();
	reblurInitAttempted = false;
	reblurRecoveryFullRes = false;
	resetReblurHistory = true;
}

void ScreenSpaceReflections::SetupTraceResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;
	ReleaseTraceResources();
	const auto full = NRDRendering::FullSize();
	NRDRendering::LogMemory("before SSR Hi-Z", uint32_t(full.x), uint32_t(full.y));
	logger::debug("ScreenSpaceReflections: creating textures");
	{
		auto mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		D3D11_TEXTURE2D_DESC texDesc;
		Util::AsReal(mainTex.texture)->GetDesc(&texDesc);
		NRDRendering::EyeTextureDesc(texDesc);

		uint32_t fullW = texDesc.Width;
		uint32_t fullH = texDesc.Height;

		// Hi-Z depth pyramid (R32F, raw NDC depth with min-Z mip chain)
		{
			uint minDim = std::min(fullW, fullH);
			numHiZMips = 1;
			while ((minDim >> numHiZMips) >= 16 && numHiZMips < kMaxHiZMips)
				++numHiZMips;

			if (minDim < 64u)
				throw std::runtime_error("SSR: main render target too small for seven Hi-Z mips");
			numHiZMips = std::max(numHiZMips, 7u);

			D3D11_TEXTURE2D_DESC hizDesc{
				.Width = fullW,
				.Height = fullH,
				.MipLevels = numHiZMips,
				.ArraySize = 1,
				.Format = DXGI_FORMAT_R32_FLOAT,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			};
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
				.Format = hizDesc.Format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = 0, .MipLevels = numHiZMips }
			};
			texHiZDepth = eastl::make_unique<Texture2D>(hizDesc, "SSR::HiZDepth");
			texHiZDepth->CreateSRV(srvDesc);

			for (uint i = 0; i < numHiZMips; i++) {
				D3D11_SHADER_RESOURCE_VIEW_DESC mipSrvDesc = {
					.Format = hizDesc.Format,
					.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MostDetailedMip = i, .MipLevels = 1 }
				};
				DX::ThrowIfFailed(device->CreateShaderResourceView(texHiZDepth->resource.get(), &mipSrvDesc, hiZDepthSRVs[i].put()));
				Util::SetResourceName(hiZDepthSRVs[i].get(), "SSR::HiZDepth SRV mip%u", i);

				D3D11_UNORDERED_ACCESS_VIEW_DESC mipUavDesc = {
					.Format = hizDesc.Format,
					.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MipSlice = i }
				};
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(texHiZDepth->resource.get(), &mipUavDesc, hiZDepthUAVs[i].put()));
				Util::SetResourceName(hiZDepthUAVs[i].get(), "SSR::HiZDepth UAV mip%u", i);
			}
		}
		// Pad the half-resolution base to whole 16x16 groups. All five mip UAVs
		// then have complete cells, including for odd eye dimensions.
		D3D11_TEXTURE2D_DESC colorDesc{
			.Width = ((fullW + 31u) / 32u) * 16u,
			.Height = ((fullH + 31u) / 32u) * 16u,
			.MipLevels = kColorPyramidMips,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		};
		texColorPyramid = eastl::make_unique<Texture2D>(colorDesc, "SSR::ColorPyramid");
		texColorPyramid->CreateSRV({ .Format = colorDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = kColorPyramidMips } });
		for (uint i = 0; i < kColorPyramidMips; ++i) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{
				.Format = colorDesc.Format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = i }
			};
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(texColorPyramid->resource.get(), &desc, colorPyramidUAVs[i].put()));
			Util::SetResourceName(colorPyramidUAVs[i].get(), "SSR::ColorPyramid UAV mip%u", i);
		}
	}
	NRDRendering::LogMemory("after SSR Hi-Z", uint32_t(full.x), uint32_t(full.y));
}

void ScreenSpaceReflections::SetupNRDResources(uint32_t a_width, uint32_t a_height)
{
	D3D11_TEXTURE2D_DESC specDesc{
		.Width = a_width,
		.Height = a_height,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
		.SampleDesc = { 1, 0 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = specDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
	};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = specDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 }
	};

	resetReblurHistory = true;
	outputReady = false;
	nrdReblurSpecular.Shutdown();
	texNRDSpecOutput.reset();
	const bool wantsReblur = WantsReblur() && NRDRendering::Service().CanDenoise() && NRDRendering::Service().AreGuidesReady();
	NRDRendering::LogMemory("before SSR outputs", a_width, a_height);
	if (!texNRDSpecInput || texNRDSpecInput->desc.Width != a_width || texNRDSpecInput->desc.Height != a_height) {
		texNRDSpecInput.reset();
		texNRDSpecInput = eastl::make_unique<Texture2D>(specDesc, "SSR::NRDInput");
		texNRDSpecInput->CreateSRV(srvDesc);
		texNRDSpecInput->CreateUAV(uavDesc);
	}

	reblurInitAttempted = wantsReblur;
	lastReblurAttemptFrame = globals::state->frameCount;
	if (wantsReblur) {
		try {
			texNRDSpecOutput = eastl::make_unique<Texture2D>(specDesc, "SSR::NRDOutput");
			texNRDSpecOutput->CreateSRV(srvDesc);
			texNRDSpecOutput->CreateUAV(uavDesc);
			if (!nrdReblurSpecular.Init(a_width, a_height, nrd::Denoiser::REBLUR_SPECULAR, 0))
				DisableReblurForRetry();
		} catch (const std::exception& e) {
			logger::warn("[SSR] Optional REBLUR allocation failed: {}", e.what());
			DisableReblurForRetry();
		}
	}
	NRDRendering::LogMemory("after SSR outputs", a_width, a_height);
}

void ScreenSpaceReflections::DisableReblurForRetry()
{
	nrdReblurSpecular.Shutdown();
	texNRDSpecOutput.reset();
	reblurRecoveryFullRes = true;
	reblurInitAttempted = true;
	lastReblurAttemptFrame = globals::state->frameCount;
	resetReblurHistory = true;
}

bool ScreenSpaceReflections::WantsReblur() const
{
	return settings.Enabled && settings.EnableREBLUR && globals::features::dynamicCubemaps.loaded;
}

void ScreenSpaceReflections::ClearShaderCache()
{
	if (globals::game::isVR)
		NRDStereo::InvalidateStereo();
	resetReblurHistory = true;
	outputReady = false;
	denoisedThisFrame = false;
	prefilterHiZDepthCompute = nullptr;
	prefilterHiZMipsCompute = nullptr;
	depthDownsampleCompute = nullptr;
	prefilterColorCompute = nullptr;
	specularGICompute = nullptr;
	CompileComputeShaders();
}

void ScreenSpaceReflections::CompileComputeShaders()
{
	{
		auto path = std::filesystem::path("Data\\Shaders\\ScreenSpaceReflections") / "prefilterHiZDepth.cs.hlsl";
		if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), {}, "cs_5_0")))
			prefilterHiZDepthCompute.attach(rawPtr);
		if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), { { "FUSED_HIZ_MIPS", "" } }, "cs_5_0")))
			prefilterHiZMipsCompute.attach(rawPtr);
	}
	{
		auto path = std::filesystem::path("Data\\Shaders\\ScreenSpaceReflections") / "depthDownsample.cs.hlsl";
		if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), {}, "cs_5_0")))
			depthDownsampleCompute.attach(rawPtr);
	}
	{
		auto path = std::filesystem::path("Data\\Shaders\\ScreenSpaceReflections") / "prefilterColor.cs.hlsl";
		if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), {}, "cs_5_0")))
			prefilterColorCompute.attach(rawPtr);
	}
	CompileSpecularTraceShader();

	recompileFlag = false;
}

void ScreenSpaceReflections::CompileSpecularTraceShader()
{
	specularGICompute = nullptr;
	std::vector<std::pair<const char*, const char*>> defines;
	tracedHalfRes = settings.HalfRes && CanDenoise() && !reblurRecoveryFullRes;
	if (tracedHalfRes)
		defines.push_back({ "SSR_HALF", "" });
	if (globals::features::dynamicCubemaps.loaded)
		defines.push_back({ "DYNAMIC_CUBEMAPS", "" });
	if (globals::features::skylighting.loaded)
		defines.push_back({ "SKYLIGHTING", "" });
	if (globals::features::ibl.loaded)
		defines.push_back({ "IBL", "" });
	auto path = std::filesystem::path("Data\\Shaders\\ScreenSpaceReflections") / "specularGI.cs.hlsl";
	if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), defines, "cs_5_0")))
		specularGICompute.attach(rawPtr);
}

bool ScreenSpaceReflections::CanDenoise() const
{
	return settings.EnableREBLUR && nrdReblurSpecular.IsValid() && NRDRendering::Service().CanDenoise() && NRDRendering::Service().AreGuidesReady();
}

bool ScreenSpaceReflections::ShadersOK()
{
	return prefilterHiZDepthCompute && prefilterHiZMipsCompute && depthDownsampleCompute && prefilterColorCompute && specularGICompute;
}

void ScreenSpaceReflections::UpdateSB()
{
	float2 res = { (float)texHiZDepth->desc.Width, (float)texHiZDepth->desc.Height };
	const float2 dynres = NRDRendering::ActiveSize();

	SSRCB data;
	data.TexDim = res;
	data.RcpTexDim = float2(1.0f) / res;
	data.FrameDim = dynres;
	data.RcpFrameDim = float2(1.0f) / dynres;
	data.FrameIndex = globals::state->frameCount;

	data.SpecMaxSteps = settings.SpecMaxSteps;
	data.SpecMaxMips = std::min((uint)settings.SpecMaxSteps, numHiZMips);
	data.SpecThickness = settings.SpecThickness;
	data.NormalBias = settings.NormalBias;
	data.BRDFBias = settings.BRDFBias;
	data.OcclusionStrength = settings.OcclusionStrength;
	data.SpecUseDynamicCubemap = (settings.UseDynamicCubemapsAsFallback && globals::features::dynamicCubemaps.loaded) ? 1u : 0u;
	data.SpecCubemapMult = settings.SpecCubemapMult;
	data.HitDistA = settings.HitDistA;
	data.HitDistB = settings.HitDistB;
	data.HitDistC = settings.HitDistC;
	data.MaxTraceRoughness = settings.MaxTraceRoughness;

	ssrCB->Update(data);
}

void ScreenSpaceReflections::DrawSSR()
{
	const auto generation = globals::features::nrd.GetHistoryGeneration();
	if (generation != seenNRDHistoryGeneration) {
		seenNRDHistoryGeneration = generation;
		QueueHistoryReset();
	}
	outputReady = false;
	denoisedThisFrame = false;

	if (queuedEnabledChange.exchange(false)) {
		resetReblurHistory = true;
	}
	// Track effective IBL state separately in each eye instance, including Effects 11 overrides.
	const auto iblData = globals::features::ibl.loaded ? globals::features::ibl.GetCommonBufferData() : IBL::PerFrame{};
	const std::array<uint, 3> fallbackIBLMode{ settings.UseDynamicCubemapsAsFallback ? 1u : 0u, iblData.EnableIBL, iblData.DALCMode };
	if (fallbackIBLMode != lastFallbackIBLMode) {
		lastFallbackIBLMode = fallbackIBLMode;
		QueueHistoryReset();
	}
	if (queuedHistoryReset.exchange(false))
		resetReblurHistory = true;

	if (!settings.Enabled || !globals::features::dynamicCubemaps.loaded) {
		ReleaseTraceResources();
		return;
	}
	if (globals::state->isMapMenuOpen || !ssrCB || !pointClampSampler || !linearClampSampler)
		return;
	const auto full = NRDRendering::FullSize();
	const auto active = NRDRendering::ActiveSize();
	if (active.x < 1 || active.y < 1 || full.x < 64 || full.y < 64)
		return;
	const bool needTraceResources = !texHiZDepth || texHiZDepth->desc.Width != uint32_t(full.x) || texHiZDepth->desc.Height != uint32_t(full.y);
	if (needTraceResources && NRDRendering::ShouldDeferAllocation())
		return;
	if (resourceFailure && globals::state->frameCount - lastFailedAllocationFrame < 120u)
		return;
	const auto& guideService = NRDRendering::Service();
	const bool wantsReblur = WantsReblur() && guideService.CanDenoise() && guideService.AreGuidesReady();
	try {
		if (needTraceResources)
			SetupTraceResources();
		const auto align16 = [](float v) { return (uint32_t(std::ceil(std::max(1.f, v))) + 15u) & ~15u; };
		uint32_t width = globals::game::isVR ? uint32_t(full.x) : std::min(uint32_t(full.x), std::max(align16(active.x), texNRDSpecInput ? texNRDSpecInput->desc.Width : 0u));
		uint32_t height = globals::game::isVR ? uint32_t(full.y) : std::min(uint32_t(full.y), std::max(align16(active.y), texNRDSpecInput ? texNRDSpecInput->desc.Height : 0u));
		if (wantsReblur)
			guideService.GetResourceExtent(width, height);
		if (!texNRDSpecInput || texNRDSpecInput->desc.Width != width || texNRDSpecInput->desc.Height != height || wantsReblur != reblurInitAttempted ||
			(wantsReblur && !nrdReblurSpecular.IsValid() && globals::state->frameCount - lastReblurAttemptFrame >= 120u && !NRDRendering::ShouldDeferAllocation()))
			SetupNRDResources(width, height);
		resourceFailure = false;
	} catch (const std::exception& e) {
		logger::error("[SSR] Resource allocation failed: {} (device status 0x{:08X})", e.what(), uint32_t(globals::d3d::device->GetDeviceRemovedReason()));
		ReleaseTraceResources();
		resourceFailure = true;
		lastFailedAllocationFrame = globals::state->frameCount;
		return;
	}

	if ((settings.HalfRes && CanDenoise() && !reblurRecoveryFullRes) != tracedHalfRes) {
		recompileFlag = true;
		resetReblurHistory = true;
	}

	if (recompileFlag)
		ClearShaderCache();

	if (!(settings.Enabled && globals::features::dynamicCubemaps.loaded && ShadersOK() && texHiZDepth && texColorPyramid && texNRDSpecInput))
		return;

	if (globals::state->isMapMenuOpen)
		return;

	ZoneScoped;
	CS_GPU_PASS("ScreenSpaceReflections::Total");

	const uint frame = globals::state->frameCount;
	if (globals::state->ShouldResetHistory() || frame != lastDrawnFrame + 1u)
		resetReblurHistory = true;
	lastDrawnFrame = frame;

	UpdateSB();
	BuildHiZ();
	BuildColorPyramid();
	TraceSpecular();

	if (CanDenoise()) {
		try {
			denoisedThisFrame = DenoiseSpecular();
		} catch (const std::exception& e) {
			logger::warn("[SSR] Optional REBLUR dispatch failed: {}", e.what());
			NRDRendering::ClearComputeBindings();
			denoisedThisFrame = false;
		}
		resetReblurHistory = !denoisedThisFrame;
		if (denoisedThisFrame) {
			reblurRecoveryFullRes = false;
		} else {
			DisableReblurForRetry();
			if (tracedHalfRes) {
				// The sparse trace is not a valid raw result. Reuse Hi-Z and
				// re-trace the active rect using the full-resolution permutation.
				CompileSpecularTraceShader();
				if (!specularGICompute) {
					recompileFlag = true;
					return;
				}
				TraceSpecular();
			}
		}
	}
	outputReady = !tracedHalfRes || denoisedThisFrame;
	lastOutputFrame = globals::state->frameCount;
}

void ScreenSpaceReflections::BindTraceState()
{
	auto context = globals::d3d::context;
	NRDRendering::BindEye();
	auto cb = ssrCB->CB();
	context->CSSetConstantBuffers(1, 1, &cb);
	globals::state->BindSharedDataCS(context);
	ID3D11SamplerState* samplers[2] = { pointClampSampler.get(), linearClampSampler.get() };
	context->CSSetSamplers(0, 2, samplers);
}

namespace
{
	void ClearSSRViews()
	{
		auto context = globals::d3d::context;
		ID3D11ShaderResourceView* nullSRVs[8] = {};
		ID3D11UnorderedAccessView* nullUAVs[8] = {};
		context->CSSetShaderResources(0, 8, nullSRVs);
		context->CSSetShaderResources(18, 2, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
	}
}

void ScreenSpaceReflections::ClearTraceState()
{
	ClearSSRViews();
	auto context = globals::d3d::context;
	ID3D11Buffer* cb = nullptr;
	ID3D11SamplerState* samplers[2] = {};
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, 2, samplers);
	context->CSSetShader(nullptr, nullptr, 0);
}

void ScreenSpaceReflections::BuildHiZ()
{
	BindTraceState();
	auto context = globals::d3d::context;
	const auto size = NRDRendering::ActiveSize();
	const auto dynres = size;
	CS_GPU_PASS("ScreenSpaceReflections::HiZDepth");

	uint firstDownsampleMip = 0;
	const bool canFuseFirstFiveMips = numHiZMips >= 5 &&
	                                  (texHiZDepth->desc.Width & 15u) == 0 &&
	                                  (texHiZDepth->desc.Height & 15u) == 0;
	if (canFuseFirstFiveMips) {
		// Build mip 0-4 in one pass. Each group covers a 16x16 source tile,
		// then performs the same min-Z reduction in group-shared memory.
		ClearSSRViews();
		auto srv = NRDRendering::Crop(NRDRendering::Input::Depth, Util::GetCurrentSceneDepthSRV(false));
		context->CSSetShaderResources(0, 1, &srv);
		std::array<ID3D11UnorderedAccessView*, 5> uavs;
		for (uint i = 0; i < (uint)uavs.size(); ++i)
			uavs[i] = hiZDepthUAVs[i].get();
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(prefilterHiZMipsCompute.get(), nullptr, 0);
		context->Dispatch(((uint)dynres.x + 15) / 16, ((uint)dynres.y + 15) / 16, 1);
		firstDownsampleMip = 4;
	} else {
		// Small or non-16-aligned render targets keep the generic path so its
		// NPOT edge-reduction behavior remains unchanged.
		ClearSSRViews();
		auto srv = NRDRendering::Crop(NRDRendering::Input::Depth, Util::GetCurrentSceneDepthSRV(false));
		context->CSSetShaderResources(0, 1, &srv);
		ID3D11UnorderedAccessView* uav = hiZDepthUAVs[0].get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(prefilterHiZDepthCompute.get(), nullptr, 0);
		context->Dispatch(((uint)dynres.x + 7) / 8, ((uint)dynres.y + 7) / 8, 1);
	}

	// Min-Z downsample mip chain
	for (uint i = firstDownsampleMip; i < numHiZMips - 1; ++i) {
		// Round up: the ray march addresses cell floor(dynamicSize / 2^mip), which is a partial cell whenever the
		// dynamic size is not a multiple of the mip's texel size. Rounding down left that cell holding depth from
		// whatever render scale last covered it. The shader bounds writes by the mip's real dimensions.
		const uint shift = i + 1;
		uint outW = std::max(1u, ((uint)size.x + (1u << shift) - 1) >> shift);
		uint outH = std::max(1u, ((uint)size.y + (1u << shift) - 1) >> shift);

		ClearSSRViews();
		ID3D11ShaderResourceView* inSrv = hiZDepthSRVs[i].get();
		ID3D11UnorderedAccessView* outUav = hiZDepthUAVs[i + 1].get();
		context->CSSetShaderResources(0, 1, &inSrv);
		context->CSSetUnorderedAccessViews(0, 1, &outUav, nullptr);
		context->CSSetShader(depthDownsampleCompute.get(), nullptr, 0);
		context->Dispatch((outW + 7) / 8, (outH + 7) / 8, 1);
	}

	ClearTraceState();
}

void ScreenSpaceReflections::BuildColorPyramid()
{
	BindTraceState();
	auto context = globals::d3d::context;
	CS_GPU_PASS("ScreenSpaceReflections::ColorPyramid");
	auto main = globals::game::renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]];
	const auto size = NRDRendering::ActiveSize();
	ClearSSRViews();
	auto* srv = NRDRendering::Crop(NRDRendering::Input::Main, Util::AsReal(main.SRV));
	if (!srv) {
		ClearTraceState();
		throw std::runtime_error("SSR: missing scene color for prefilter");
	}
	context->CSSetShaderResources(0, 1, &srv);
	std::array<ID3D11UnorderedAccessView*, kColorPyramidMips> uavs{};
	for (uint i = 0; i < kColorPyramidMips; ++i)
		uavs[i] = colorPyramidUAVs[i].get();
	context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	context->CSSetShader(prefilterColorCompute.get(), nullptr, 0);
	context->Dispatch(((uint)size.x + 31u) / 32u, ((uint)size.y + 31u) / 32u, 1);
	ClearTraceState();
}

void ScreenSpaceReflections::TraceSpecular()
{
	BindTraceState();
	auto context = globals::d3d::context;
	auto rts = globals::game::renderer->GetRuntimeData().renderTargets;
	const auto size = NRDRendering::ActiveSize();
	const auto resolution = std::array{ (uint)size.x, (uint)size.y };
	CS_GPU_PASS("ScreenSpaceReflections::SpecularGI");

	auto normal = rts[NORMALROUGHNESS];
	auto main = rts[globals::deferred->forwardRenderTargets[0]];

	auto& dynamicCubemaps = globals::features::dynamicCubemaps;
	auto& ibl = globals::features::ibl;
	auto& skylighting = globals::features::skylighting;

	ClearSSRViews();
	std::array<ID3D11ShaderResourceView*, 8> specSRVs = { nullptr };
	specSRVs[0] = NRDRendering::Crop(NRDRendering::Input::Depth, Util::GetCurrentSceneDepthSRV(false));
	specSRVs[1] = NRDRendering::Crop(NRDRendering::Input::Normal, Util::AsReal(normal.SRV));
	specSRVs[2] = NRDRendering::Crop(NRDRendering::Input::Main, Util::AsReal(main.SRV));
	specSRVs[3] = texHiZDepth->srv.get();
	specSRVs[4] = dynamicCubemaps.loaded ? dynamicCubemaps.envTexture->srv.get() : nullptr;
	specSRVs[5] = dynamicCubemaps.loaded ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr;
	specSRVs[6] = dynamicCubemaps.loaded && skylighting.loaded && skylighting.texProbeArray ? skylighting.texProbeArray->srv.get() : nullptr;
	specSRVs[7] = texColorPyramid->srv.get();
	ID3D11ShaderResourceView* iblViews[2] = { ibl.loaded && ibl.envIBLTexture ? ibl.envIBLTexture->srv.get() : nullptr, ibl.loaded && ibl.skyIBLTexture ? ibl.skyIBLTexture->srv.get() : nullptr };

	ID3D11UnorderedAccessView* specUAV = texNRDSpecInput->uav.get();

	context->CSSetShaderResources(0, (uint)specSRVs.size(), specSRVs.data());
	context->CSSetShaderResources(76, 2, iblViews);
	ID3D11ShaderResourceView* skyViews[2] = { skylighting.loaded && skylighting.texProbeCoverage ? skylighting.texProbeCoverage->srv.get() : nullptr, skylighting.loaded && skylighting.texZenithOcclusion ? skylighting.texZenithOcclusion->srv.get() : nullptr };
	context->CSSetShaderResources(18, 2, skyViews);
	context->CSSetUnorderedAccessViews(0, 1, &specUAV, nullptr);
	context->CSSetShader(specularGICompute.get(), nullptr, 0);

	uint specDispatchX = tracedHalfRes ? (resolution[0] + 1) / 2 : resolution[0];
	uint specDispatchY = resolution[1];

	context->Dispatch((specDispatchX + 7u) >> 3, (specDispatchY + 7u) >> 3, 1);

	iblViews[0] = iblViews[1] = nullptr;
	context->CSSetShaderResources(76, 2, iblViews);
	ClearTraceState();
}

bool ScreenSpaceReflections::DenoiseSpecular()
{
	auto& nrdSvc = NRDRendering::Service();
	CS_GPU_PASS("ScreenSpaceReflections::ReblurSpecular");

	if (!nrdSvc.RefreshMotionVectors()) {
		return false;
	}
	auto commonSettings = nrdSvc.GetCommonSettings();
	commonSettings.splitScreen = settings.Reblur.SplitScreen;
	commonSettings.enableValidation = settings.Reblur.EnableValidation;
	if (resetReblurHistory)
		commonSettings.accumulationMode = nrd::AccumulationMode::CLEAR_AND_RESTART;
	nrdReblurSpecular.SetCommonSettings(commonSettings);

	nrdSvc.ApplyReblurSettings(reblurSpecularSettings, settings.Reblur,
		tracedHalfRes ? nrd::CheckerboardMode::BLACK : nrd::CheckerboardMode::OFF);
	reblurSpecularSettings.hitDistanceParameters.A = settings.HitDistA;
	reblurSpecularSettings.hitDistanceParameters.B = settings.HitDistB;
	reblurSpecularSettings.hitDistanceParameters.C = settings.HitDistC;
	reblurSpecularSettings.specularPrepassBlurRadius = std::max(settings.SpecularPrepassBlurRadius, 0.0f);
	reblurSpecularSettings.usePrepassOnlyForSpecularMotionEstimation = settings.UsePrepassOnlyForSpecularMotionEstimation;
	nrdReblurSpecular.SetDenoiserSettings(&reblurSpecularSettings);

	nrdReblurSpecular.SetNamedSRV(nrd::ResourceType::IN_MV, nrdSvc.GetMotionVectorSRV());
	nrdReblurSpecular.SetNamedUAV(nrd::ResourceType::IN_MV, nrdSvc.GetMotionVectorUAV());
	nrdReblurSpecular.SetNamedSRV(nrd::ResourceType::IN_NORMAL_ROUGHNESS, nrdSvc.GetNormalRoughnessSRV());
	nrdReblurSpecular.SetNamedSRV(nrd::ResourceType::IN_VIEWZ, nrdSvc.GetViewZSRV());
	nrdReblurSpecular.SetNamedSRV(nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST, texNRDSpecInput->srv.get());
	nrdReblurSpecular.SetNamedSRV(nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, texNRDSpecOutput->srv.get());
	nrdReblurSpecular.SetNamedUAV(nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, texNRDSpecOutput->uav.get());

	const bool success = nrdReblurSpecular.Dispatch();
	ClearTraceState();
	return success;
}

ID3D11ShaderResourceView* ScreenSpaceReflections::GetOutputTexture()
{
	if (!outputReady || lastOutputFrame != globals::state->frameCount || !loaded || !settings.Enabled)
		return nullptr;
	if (denoisedThisFrame)
		return texNRDSpecOutput->srv.get();
	return texNRDSpecInput->srv.get();
}

ScreenSpaceReflections::SharedData ScreenSpaceReflections::GetCommonBufferData()
{
	SharedData data;
	data.Enabled = loaded && settings.Enabled ? (globals::game::isVR ? NRDStereo::SpecularMask() : (GetOutputTexture() ? 1u : 0u)) : 0u;
	data.SpecularMult = settings.SpecularMult;
	data.SpecCubemapMult = settings.UseDynamicCubemapsAsFallback && globals::features::dynamicCubemaps.loaded ? settings.SpecCubemapMult : 0.0f;
	data.pad0 = 0;
	return data;
}
