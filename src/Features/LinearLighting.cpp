#include "LinearLighting.h"

#include <DirectXTex.h>

#include "../I18n/I18n.h"
#include "Features/PostProcessing.h"
#include "GpuPass.h"
#include "PostProcessingMode.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Util.h"

#include "Effects11.h"
#include "Effects11/SettingManager.h"
#include "Globals.h"
#include "Utils/ColorSpace.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"

#include <algorithm>
#include <cmath>

#undef GetObject

#define I18N_KEY_PREFIX "feature.linear_lighting."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LinearLighting::Settings,
	enableLinearLighting,
	enableACEScg,
	conversionSaturation,
	ambientMult)

namespace
{
	constexpr float kDiffuseGamma = 2.2f;
	constexpr float kDiffuseMidReflectance = 0.5f;
	constexpr float kDiffuseWhiteReflectance = 1.0f;
	constexpr float kDiffuseEncodedMidpoint = 0.5f;
	const float kDiffuseCurve = []() {
		const float midpoint = std::pow(kDiffuseEncodedMidpoint, kDiffuseGamma);
		return kDiffuseMidReflectance * (1.0f - midpoint) / (midpoint * (kDiffuseWhiteReflectance - kDiffuseMidReflectance));
	}();
	constexpr float kSaturationMin = 0.0f;
	constexpr float kSaturationMax = 1.0f;
	constexpr std::array kLinearSRGBLuminanceWeights{ 0.2125f, 0.7154f, 0.0721f };
	constexpr float kSRGBEncodedThreshold = 0.04045f;
	constexpr float kSRGBLinearScale = 12.92f;
	constexpr float kSRGBOffset = 0.055f;
	constexpr float kSRGBScale = 1.055f;
	constexpr float kSRGBExponent = 2.4f;
	constexpr float kMultiplierMin = 0.0f;
	constexpr float kMultiplierMax = 5.0f;
	constexpr float kMinimumSunlightScale = 1e-4f;

	void SanitizeSettings(LinearLighting::Settings& a_settings)
	{
		const LinearLighting::Settings defaults{};
		a_settings.conversionSaturation = Util::ClampFiniteOrDefault(a_settings.conversionSaturation, kSaturationMin, kSaturationMax, defaults.conversionSaturation);
		a_settings.ambientMult = Util::ClampFinite(a_settings.ambientMult, kMultiplierMin, kMultiplierMax, defaults.ambientMult);
	}

	float3 ToWorkingGamut(const RE::NiColor& a_linearSrgb, bool a_useACEScg)
	{
		const float3 color{ a_linearSrgb.red, a_linearSrgb.green, a_linearSrgb.blue };
		if (!a_useACEScg)
			return color;
		static const auto srgbToACEScg = getWhiteAdaptedRGBMatrix("sRGB", "ACEScg").Transpose();
		return DirectX::SimpleMath::Vector3::Transform(color, srgbToACEScg);
	}
}

void LinearLighting::DrawSettings()
{
	PostProcessingMode::DrawSelector();
	ImGui::Spacing();
	const bool overridden = PostProcessingMode::Get() != PostProcessingMode::Mode::PostProcessing;
	const auto* lockReason = Feature::FindSettingsLockReason(GetShortName());
	const Util::LockedSection modeLock(overridden, lockReason ? lockReason : T(TKEY("off_in_vanilla"), "Vanilla rendering is not compatible with Linear Lighting. Select Post Processing above to use these settings."));

	{
		SettingsControl::ProxyScope proxy(&settings.enableLinearLighting, 1.0f);
		proxy.CompareStoredNumber(settings.enableLinearLighting);
		bool enabledDisplay = IsSelectedByMode();
		if (ImGui::Checkbox(T(TKEY("enable"), "Enable Linear Lighting"), &enabledDisplay) && !SettingsControl::IsReplicating()) {
			settings.enableLinearLighting = enabledDisplay;
			weatherLightingColorsInitialized = false;
		}
	}
	Util::AddTooltip(T(TKEY("follows_mode_tooltip"),
						 "Linear Lighting is optional in Post Processing mode. Physical Sky requires it."),
		Util::kTooltipWhenDisabled);
	Util::CheckboxFlag(T(TKEY("enable_acescg"), "Enable ACEScg Wide Gamut"), settings.enableACEScg);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enable_acescg_tooltip"),
							  "Render in ACEScg color space for wider gamut and more accurate lighting.\n"
							  "Requires Linear Lighting and Post Processing enabled.\n"
							  "All sRGB-gamut textures and colors will be converted to ACEScg during shading."));

	ImGui::SliderFloat(T(TKEY("vanilla_diffuse_saturation"), "Conversion Saturation"), &settings.conversionSaturation, kSaturationMin, kSaturationMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("ambient_multiplier"), "Ambient Multiplier"), &settings.ambientMult, kMultiplierMin, kMultiplierMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
}

void LinearLighting::LoadSettings(json& o_json)
{
	settings = o_json;
	if (!o_json.contains("conversionSaturation")) {
		if (const auto legacy = o_json.find("vanillaDiffuseSaturation"); legacy != o_json.end() && legacy->is_number())
			settings.conversionSaturation = legacy->get<float>();
	}
	SanitizeSettings(settings);
	weatherLightingColorsInitialized = false;
}

void LinearLighting::SaveSettings(json& o_json)
{
	SanitizeSettings(settings);
	o_json = settings;
}

void LinearLighting::RestoreDefaultSettings()
{
	settings = {};
	weatherLightingColorsInitialized = false;
}

void LinearLighting::SetupResources()
{
	PerGeometryCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PerGeometryData>(), "LinearLighting::PerGeometryCB");
	lastPerGeometryData.Reset();
	CompileSceneGammaDecodeShader();
	sceneGammaActive = false;
	weatherLightingColorsInitialized = false;
}

void LinearLighting::ClearShaderCache()
{
	globals::state->RequestHistoryReset();
	CompileSceneGammaDecodeShader();
}

void LinearLighting::CompileSceneGammaDecodeShader()
{
	sceneGammaDecodeCS.Reset();
	if (!globals::game::renderer) {
		logger::warn("[LinearLighting] Renderer unavailable; scene gamma decode disabled");
		return;
	}

	auto& mainTarget = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN];
	if (!mainTarget.UAV) {
		logger::warn("[LinearLighting] kMAIN has no UAV; scene gamma decode disabled");
		return;
	}

	D3D11_UNORDERED_ACCESS_VIEW_DESC mainUAVDesc{};
	Util::AsReal(mainTarget.UAV)->GetDesc(&mainUAVDesc);
	if (!State::SupportsTypedUAVLoad(mainUAVDesc.Format)) {
		logger::warn("[LinearLighting] kMAIN format lacks typed UAV load support; scene gamma decode disabled");
		return;
	}

	sceneGammaDecodeCS.Get(L"Data\\Shaders\\LinearLighting\\SceneGammaDecodeCS.hlsl", {}, "cs_5_0");
}

void LinearLighting::Reset()
{
	if (!sceneGammaDecodeCS.Pending())
		return;
	sceneGammaDecodeCS.Publish();
	if (sceneGammaDecodeCS)
		globals::state->RequestHistoryReset();
}

void LinearLighting::OnWorldRenderBegin()
{
	sceneGammaActive = false;
	globals::state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::GammaRenderTarget);

	if (!globals::state->inWorld || !IsLinearLightingActive())
		return;

	sceneGammaActive = true;
	globals::state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::GammaRenderTarget);
}

void LinearLighting::OnWorldRenderEnd(RE::RENDER_TARGET a_renderTarget)
{
	if (!globals::state) {
		sceneGammaActive = false;
		return;
	}
	constexpr auto gammaRenderTarget = static_cast<uint32_t>(State::ExtraShaderDescriptors::GammaRenderTarget);
	if (!sceneGammaActive && (globals::state->permutationData.ExtraShaderDescriptor & gammaRenderTarget) == 0)
		return;
	const SKSE::stl::scope_exit completeSceneGamma([this]() noexcept {
		sceneGammaActive = false;
		globals::state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::GammaRenderTarget);
	});
	if (!sceneGammaActive || (globals::state->permutationData.ExtraShaderDescriptor & gammaRenderTarget) == 0)
		return;

	const auto targetIndex = static_cast<size_t>(a_renderTarget);
	if (!sceneGammaDecodeCS || !globals::game::renderer || targetIndex >= static_cast<size_t>(Util::GetRenderTargetCount()))
		return;

	auto& target = globals::game::renderer->GetRuntimeData().renderTargets[targetIndex];
	auto* targetUAV = Util::AsReal(target.UAV);
	if (!targetUAV)
		return;
	if (!globals::d3d::context || !globals::state->sharedDataCB || !globals::state->featureDataCB)
		return;

	uint32_t width = 0;
	uint32_t height = 0;
	if (a_renderTarget == RE::RENDER_TARGET::kMAIN) {
		const auto screenSize = Util::ConvertToDynamic(globals::state->screenSize, true);
		if (!std::isfinite(screenSize.x) || !std::isfinite(screenSize.y) || screenSize.x <= 0.0f || screenSize.y <= 0.0f)
			return;
		width = static_cast<uint32_t>(std::ceil(screenSize.x));
		height = static_cast<uint32_t>(std::ceil(screenSize.y));
	} else {
		if (!target.texture)
			return;
		D3D11_TEXTURE2D_DESC textureDesc{};
		Util::AsReal(target.texture)->GetDesc(&textureDesc);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		targetUAV->GetDesc(&uavDesc);
		if (uavDesc.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D)
			return;
		const auto mipLevel = uavDesc.Texture2D.MipSlice;
		if (mipLevel >= 32 || (textureDesc.MipLevels != 0 && mipLevel >= textureDesc.MipLevels))
			return;
		width = std::max(textureDesc.Width >> mipLevel, 1u);
		height = std::max(textureDesc.Height >> mipLevel, 1u);
	}
	if (width == 0 || height == 0)
		return;

	CS_GPU_PASS("LinearLighting::DecodeScene");
	auto* context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);
	context->CSSetShader(sceneGammaDecodeCS.get(), nullptr, 0);
	globals::state->BindSharedDataCS(context);
	context->CSSetUnorderedAccessViews(0, 1, &targetUAV, nullptr);

	context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

	ID3D11UnorderedAccessView* nullUAV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
}

void LinearLighting::OnBeforePostProcessing(RE::RENDER_TARGET a_renderTarget)
{
	if (a_renderTarget == RE::RENDER_TARGET::kMAIN)
		OnWorldRenderEnd(a_renderTarget);
}

std::function<void()> LinearLighting::OnReflectionsRenderBegin()
{
	if (!IsLinearLightingActive() || !globals::game::renderer)
		return nullptr;

	constexpr auto gammaRenderTarget = static_cast<uint32_t>(State::ExtraShaderDescriptors::GammaRenderTarget);
	auto* const state = globals::state;
	const auto previousGammaRenderTarget = state->permutationData.ExtraShaderDescriptor & gammaRenderTarget;
	auto& clearColor = globals::game::renderer->GetRendererData().clearColor;
	const auto previousClearColor = std::to_array(clearColor);
	const auto linearLightingData = GetCommonBufferData();
	const auto reflectionClearColor = ToWorkingGamut(DecodeAuthoredColor({ clearColor[0], clearColor[1], clearColor[2] }, linearLightingData.conversionSaturation), linearLightingData.enableACEScg);
	clearColor[0] = reflectionClearColor.x;
	clearColor[1] = reflectionClearColor.y;
	clearColor[2] = reflectionClearColor.z;

	state->permutationData.ExtraShaderDescriptor &= ~gammaRenderTarget;
	return [state, &clearColor, previousClearColor, previousGammaRenderTarget]() {
		std::ranges::copy(previousClearColor, clearColor);
		state->permutationData.ExtraShaderDescriptor = (state->permutationData.ExtraShaderDescriptor & ~gammaRenderTarget) | previousGammaRenderTarget;
	};
}

void LinearLighting::Prepass()
{
	dirLightMult = 1.0f;
	if (!IsLinearLightingActive())
		return;

	lodProjectedMaterialColorScales.fill(kNoProjectedMaterialColorScale);
	if (auto* defaultObjects = RE::BGSDefaultObjectManager::GetSingleton(); defaultObjects && globals::features::truePBR.loaded) {
		constexpr std::array materialObjects{ RE::DefaultObjectID::kSnowLODMaterial, RE::DefaultObjectID::kSnowLODMaterialHD };
		for (size_t index = 0; index < materialObjects.size(); ++index) {
			auto** materialObject = defaultObjects->GetObject<RE::BGSMaterialObject>(materialObjects[index]);
			auto* materialData = globals::features::truePBR.GetPBRMaterialObjectData(materialObject ? *materialObject : nullptr);
			if (materialData && std::ranges::all_of(materialData->baseColorScale, [](float value) { return std::isfinite(value); })) {
				std::ranges::transform(materialData->baseColorScale, lodProjectedMaterialColorScales[index].begin(), [](float value) { return std::max(value, 0.0f); });
			}
		}
	}

	auto imageSpaceManager = globals::game::imageSpaceManager;
	if (!imageSpaceManager)
		return;

	dirLightMult = imageSpaceManager->GetImageSpaceData().baseData.hdr.sunlightScale;
}

struct LinearLighting::Hooks
{
	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
		{
			globals::features::linearLighting.BSLightingShader_SetupGeometry(Pass);
			func(This, Pass, RenderFlags);
			constexpr auto projectedTextureIsSRGB = static_cast<uint>(State::ExtraShaderDescriptors::ProjectedTextureIsSRGB);
			auto& descriptor = globals::state->permutationData.ExtraShaderDescriptor;
			descriptor &= ~projectedTextureIsSRGB;
			if ((globals::state->currentPixelDescriptor & static_cast<uint>(SIE::ShaderCache::LightingShaderFlags::ProjectedUV)) &&
				globals::features::linearLighting.IsLinearLightingActive()) {
				auto shadowState = globals::game::shadowState;
				GET_INSTANCE_MEMBER(PSTexture, shadowState)
				if (auto* srv = PSTexture[3]) {
					D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
					Util::AsReal(srv)->GetDesc(&viewDesc);
					if (DirectX::IsSRGB(viewDesc.Format))
						descriptor |= projectedTextureIsSRGB;
				}
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		logger::debug("[LinearLighting] Installed lighting shader hook");
	}
};

void LinearLighting::PostPostLoad()
{
	LinearLighting::Hooks::Install();
}

float3 LinearLighting::GetDirectionalIrradiance(const float4& a_dirLightColor)
{
	const auto data = GetCommonBufferData();
	if (!data.enableLinearLighting)
		return { a_dirLightColor.x, a_dirLightColor.y, a_dirLightColor.z };
	if (data.dirLightMult <= 0.0f)
		return {};

	RE::NiColor color{ a_dirLightColor.x / data.dirLightMult, a_dirLightColor.y / data.dirLightMult, a_dirLightColor.z / data.dirLightMult };
	if (!data.isDirLightLinear)
		color = DecodeAuthoredColor(color, data.conversionSaturation);
	return ToWorkingGamut(color, data.enableACEScg) * data.dirLightMult;
}

LinearLighting::PerFrameData LinearLighting::GetCommonBufferData()
{
	if (!loaded) {
		auto data = PerFrameData{};
		data.enableLinearLighting = false;
		return data;
	}
	auto data = PerFrameData{};
	data.enableLinearLighting = IsLinearLightingActive();
	data.enableACEScg = IsACEScgActive();
	if (workingSunlight) {
		auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0];
		const auto* sunLight = shadowSceneNode ? shadowSceneNode->GetRuntimeData().sunLight : nullptr;
		data.isDirLightLinear = sunLight && IsSunlightOverridden(sunLight->light.get());
	}
	data.dirLightMult = dirLightMult;

	Settings sanitizedSettings = settings;
	SanitizeSettings(sanitizedSettings);
	data.diffuseGamma = kDiffuseGamma;
	data.diffuseWhiteReflectance = kDiffuseWhiteReflectance;
	data.conversionSaturation = sanitizedSettings.conversionSaturation;
	data.diffuseCurve = kDiffuseCurve;
	data.ambientMult = sanitizedSettings.ambientMult;
	if (data.enableLinearLighting && (!weatherLightingColorsInitialized || data.conversionSaturation != weatherConversionSaturation))
		OnWeatherColorsUpdated(globals::game::sky);
	data.effectLightingColor = effectLightingColor;
	data.skyStaticsColor = skyStaticsColor;

	// Override multipliers to neutral values when ENB PP is active
	if (globals::features::effects11.loaded) {
		auto& enb = globals::features::effects11;
		if (enb.enableEffect) {
			data.ambientMult = 1.0f;
			data.dirLightMult = 1.0f;
		}
	}
	return data;
}

bool LinearLighting::IsSelectedByMode() const
{
	return loaded && settings.enableLinearLighting && PostProcessingMode::Get() == PostProcessingMode::Mode::PostProcessing;
}

bool LinearLighting::IsLinearLightingActive() const
{
	if (!IsSelectedByMode() || !sceneGammaDecodeCS || !globals::state || !globals::shaderCache ||
		!globals::shaderCache->IsEnabled() || globals::state->IsMainLoadingOrFlatMapOpen())
		return false;

	if (globals::features::effects11.loaded && globals::features::effects11.enableEffect)
		return false;

	return true;
}

bool LinearLighting::IsACEScgActive() const
{
	return settings.enableACEScg && globals::features::postProcessing.loaded && IsLinearLightingActive();
}

float3 LinearLighting::ToLinearSrgb(float3 a_color) const
{
	if (!IsACEScgActive())
		return a_color;
	static const auto acesCgToSrgb = getWhiteAdaptedRGBMatrix("ACEScg", "sRGB").Transpose();
	return DirectX::SimpleMath::Vector3::Transform(a_color, acesCgToSrgb);
}

void LinearLighting::SetSunlightColor(RE::NiLight* a_light, RE::NiColor a_color)
{
	if (!a_light)
		return;
	// Shaders gamut-transform a linear directional light, so an ACEScg input has to be stored as linear sRGB.
	const auto linearColor = ToLinearSrgb({ a_color.red, a_color.green, a_color.blue });
	a_color = { linearColor.x, linearColor.y, linearColor.z };
	// The engine and State both multiply the sun light by this scale, which an overriding color must not receive.
	if (auto* imageSpaceManager = globals::game::imageSpaceManager) {
		if (const float sunlightScale = imageSpaceManager->GetImageSpaceData().baseData.hdr.sunlightScale; sunlightScale > kMinimumSunlightScale)
			a_color = a_color * (1.0f / sunlightScale);
	}
	a_light->GetLightRuntimeData().diffuse = a_color;
	workingSunlight = a_light;
	workingSunlightColor = a_color;
}

bool LinearLighting::IsSunlightOverridden(const RE::NiLight* a_light) const
{
	return a_light && a_light == workingSunlight && a_light->GetLightRuntimeData().diffuse == workingSunlightColor;
}

float LinearLighting::GetSunlightScale()
{
	auto* imageSpaceManager = globals::game::imageSpaceManager;
	return imageSpaceManager ? imageSpaceManager->GetImageSpaceData().baseData.hdr.sunlightScale : 1.0f;
}

void LinearLighting::OnWeatherColorsUpdated(RE::Sky* a_sky)
{
	if (!a_sky || !IsLinearLightingActive()) {
		weatherLightingColorsInitialized = false;
		return;
	}

	const auto effectLightingSource =
		a_sky->skyColor[static_cast<uint>(RE::TESWeather::ColorTypes::kEffectLighting)];
	const auto skyStaticsSource =
		a_sky->skyColor[static_cast<uint>(RE::TESWeather::ColorTypes::kSkyStatics)];
	const float saturation = Util::ClampFiniteOrDefault(settings.conversionSaturation, kSaturationMin, kSaturationMax, Settings{}.conversionSaturation);
	if (weatherLightingColorsInitialized &&
		saturation == weatherConversionSaturation &&
		effectLightingSource == weatherEffectLightingSource &&
		skyStaticsSource == weatherSkyStaticsSource)
		return;

	weatherEffectLightingSource = effectLightingSource;
	weatherSkyStaticsSource = skyStaticsSource;
	weatherConversionSaturation = saturation;
	effectLightingColor = DecodeAuthoredColor(effectLightingSource, saturation);
	skyStaticsColor = DecodeAuthoredColor(skyStaticsSource, saturation);
	weatherLightingColorsInitialized = true;
}

RE::NiColor LinearLighting::DecodeAuthoredColor(RE::NiColor inColor, float saturation)
{
	const auto decode = [](float value) {
		const float magnitude = std::abs(value);
		const float linear = magnitude <= kSRGBEncodedThreshold ? magnitude / kSRGBLinearScale : std::pow((magnitude + kSRGBOffset) / kSRGBScale, kSRGBExponent);
		return std::copysign(linear, value);
	};
	RE::NiColor outColor;
	outColor.red = decode(inColor.red);
	outColor.green = decode(inColor.green);
	outColor.blue = decode(inColor.blue);
	if (saturation < kSaturationMax) {
		const float luminance = outColor.red * kLinearSRGBLuminanceWeights[0] + outColor.green * kLinearSRGBLuminanceWeights[1] + outColor.blue * kLinearSRGBLuminanceWeights[2];
		outColor.red = std::lerp(luminance, outColor.red, saturation);
		outColor.green = std::lerp(luminance, outColor.green, saturation);
		outColor.blue = std::lerp(luminance, outColor.blue, saturation);
	}
	return outColor;
}

void LinearLighting::BSLightingShader_SetupGeometry(RE::BSRenderPass* a_pass)
{
	if (!IsLinearLightingActive() || !PerGeometryCB || !globals::d3d::context)
		return;

	auto* property1 = a_pass && a_pass->geometry ? a_pass->geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
	auto lightProperty = property1 && property1->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get() ? static_cast<RE::BSLightingShaderProperty*>(property1) : nullptr;

	PerGeometryData perGeometryData{};
	if (lightProperty) {
		perGeometryData.emissiveMult = lightProperty->emissiveMult;
		const auto descriptor = static_cast<RE::BSLightingShader*>(a_pass->shader)->currentRawTechnique;
		using LightingFlags = SIE::ShaderCache::LightingShaderFlags;
		using enum SIE::ShaderCache::LightingShaderTechniques;
		if ((descriptor & static_cast<uint32_t>(LightingFlags::ProjectedUV)) != 0 && (descriptor & static_cast<uint32_t>(LightingFlags::TruePbr)) == 0) {
			const auto technique = SIE::ShaderCache::GetLightingTechnique(descriptor);
			if (technique == LODObjects || technique == LODObjectHD)
				perGeometryData.projectedMaterialColorScale = lodProjectedMaterialColorScales[technique == LODObjectHD ? 1 : 0];
		}
	}
	if (lastPerGeometryData.Differs(perGeometryData)) {
		PerGeometryCB->Update(perGeometryData);
		lastPerGeometryData.Record(perGeometryData);
	}

	ID3D11Buffer* buffer = PerGeometryCB->CB();
	globals::d3d::context->PSSetConstantBuffers(8, 1, &buffer);
}

#undef I18N_KEY_PREFIX
