#include "ScreenSpaceShadows.h"
#include "Features/DX12/DX12Control.h"
#include "Features/LODShadows.h"
#include "Features/ReverseZ.h"

#include "Features/LightLimitFix.h"
#include "Features/TerrainBlending.h"
#include "Features/VR.h"
#include "FoveatedCommon.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Upscaling.h"
#include "Util.h"
#include "Utils/ClusteredLightData.h"
#include "Utils/D3D.h"
#include <algorithm>
#include <array>
#include <cmath>

#define I18N_KEY_PREFIX "feature.screen_space_shadows."

#pragma warning(push)
#pragma warning(disable: 4838 4244)
#include "ScreenSpaceShadows/bend_sss_cpu.h"
#pragma warning(pop)

using RE::RENDER_TARGETS;

namespace
{
	constexpr UINT kLocalContactSlot = 68;  // LocalContactShadowTexture in ScreenSpaceShadows.hlsli

	struct FoveatedShadowState
	{
		bool available = false;
		bool active = false;
		float centerScale = FoveatedCommon::kCenterScaleMax;
		float centerHorizontalScale = 1.0f;
		std::array<float2, 2> centerOffsets{};
	};

	FoveatedShadowState ResolveFoveatedShadowState(const ScreenSpaceShadows::BendSettings& a_settings)
	{
		FoveatedShadowState state{};
		if (!globals::game::isVR)
			return state;

		const auto& upscaling = globals::features::upscaling;
		const auto profile = upscaling.foveatedRender.GetFoveationProfile();
		state.available = profile.available;
		if (!state.available || !a_settings.EnableFoveated)
			return state;

		state.centerScale = FoveatedCommon::ClampCenterScale(profile.coverageScale);
		state.centerHorizontalScale = FoveatedCommon::ClampCenterHorizontalScale(profile.centerHorizontalScale);
		state.centerOffsets[0] = profile.centerOffsets[0];
		state.centerOffsets[1] = profile.centerOffsets[1];
		state.active = FoveatedCommon::IsActiveCoverage(state.centerScale);
		return state;
	}

	// Only called when unavailable. Check hardware/mode blockers before opt-in/restart
	// hints, so a user on a method Foveated Render doesn't support is never told to
	// go toggle Foveated Render.
	const char* FoveatedUnavailableReason(const ScreenSpaceShadows::BendSettings& a_settings)
	{
		const auto& upscaling = globals::features::upscaling;
		if (!a_settings.Enable)
			return T(TKEY("fov_unavailable_sss_disabled"), "Requires Screen Space Shadows to be enabled.");
		const auto method = upscaling.GetUpscaleMethod();
		if (method != Upscaling::UpscaleMethod::kDLSS && method != Upscaling::UpscaleMethod::kFSR)
			return T(TKEY("fov_unavailable_not_dlss"), "Requires the DLSS or FSR upscaler: set Upscaling's method to one of them.");
		if (method == Upscaling::UpscaleMethod::kDLSS && !upscaling.streamline.featureDLSS)
			return T(TKEY("fov_unavailable_no_dlss"), "Requires DLSS, which this GPU or driver does not support.");
		if (!upscaling.foveatedRender.settings.enabled)
			return T(TKEY("fov_unavailable_foveation_off"), "Enable Foveated Render in the Upscaling settings; it takes effect after a restart.");
		if (!upscaling.foveatedRender.IsLoaded())
			return T(TKEY("fov_unavailable_restart"), "Foveated Render is enabled but needs a game restart to take effect.");
		return T(TKEY("fov_unavailable_full_coverage"), "Foveated Render currently covers the full frame, so there is nothing to foveate.");
	}

	struct SssPreset
	{
		bool foveated;
	};

	// foveated is Performance-only: SSS foveation depends on Upscaling's own boot-latched
	// foveation subrect, which Upscaling's own tiers only enable at Performance.
	constexpr SssPreset GetSssPreset(Feature::PerfProfile profile)
	{
		return { profile == Feature::PerfProfile::Performance };
	}

	FoveatedCommon::DispatchBounds BuildFoveatedBounds(
		const FoveatedShadowState& a_state,
		uint32_t a_eyeIndex,
		uint32_t a_eyeMinX,
		uint32_t a_eyeMaxX,
		uint32_t a_frameHeight)
	{
		const auto offset = a_state.centerOffsets[std::min<size_t>(a_eyeIndex, a_state.centerOffsets.size() - 1)];
		return FoveatedCommon::BuildCenteredDispatchBounds(
			a_eyeMinX,
			a_eyeMaxX,
			a_frameHeight,
			a_state.centerScale,
			offset.x,
			offset.y,
			FoveatedCommon::kCenterFeather,
			a_state.centerHorizontalScale);
	}
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceShadows::BendSettings,
	Enable,
	SampleCount,
	SurfaceThickness,
	BilinearThreshold,
	ShadowContrast,
	EnableFoveated)

void ScreenSpaceShadows::DrawStereoToggles()
{
	ImGui::Checkbox(T(TKEY("vr_stereo_sync"), "Stereo Consistency"), &enableStereoSync);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("vr_stereo_sync_tooltip"),
							  "Off: each eye computes shadows independently (may mismatch between eyes).\n"
							  "On: both eyes compute, then reconcile (matches between eyes, highest cost)."));
}

void ScreenSpaceShadows::DrawFoveatedToggle()
{
	const FoveatedShadowState foveatedState = ResolveFoveatedShadowState(bendSettings);
	{
		auto foveatedGuard = Util::DisableGuard(!foveatedState.available);
		Util::CheckboxFlag(T(TKEY("fov_screen_space_shadows"), "FOV Screen Space Shadows"), bendSettings.EnableFoveated);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("fov_screen_space_shadows_tooltip"),
			"Uses the active Upscaling FOV mask for Screen Space Shadows.\n"
			"When enabled, full-quality SSS is computed inside the FOV mask and fades to no SSS outside it.\n"
			"The mask center follows the active DLSS/upscaler foveation subrect.\n"
			"The mask area, horizontal scale, and per-eye offsets are taken from Upscaling; SSS has no separate FOV size."));
	}
	if (!foveatedState.available)
		ImGui::TextDisabled("%s", FoveatedUnavailableReason(bendSettings));
}

// Hub view: the SSS stereo sync toggle, bound to the same setting the SSS panel shows.
void ScreenSpaceShadows::DrawPerformanceSettings()
{
	DrawStereoToggles();
}

// Hub view: the FOV Screen Space Shadows toggle, bound to the same setting the SSS panel shows.
// PerformanceSectionRequiresVR() keeps this section out of the hub on flatrim.
void ScreenSpaceShadows::DrawPerformancePresets()
{
	ImGui::Indent();
	DrawFoveatedToggle();
	ImGui::Unindent();
}

// A profile drives the umbrella toggle, so enable it here (else it can't engage from Off).
// PerformanceSectionRequiresVR() keeps both functions off flatrim, so neither needs its own isVR check.
void ScreenSpaceShadows::ApplyPerformanceProfile(PerfProfile profile)
{
	const auto preset = GetSssPreset(profile);
	enableStereoSync = true;
	bendSettings.EnableFoveated = preset.foveated ? 1u : 0u;
}

bool ScreenSpaceShadows::MatchesPerformanceProfile(PerfProfile profile) const
{
	const auto preset = GetSssPreset(profile);
	return enableStereoSync &&
	       (bendSettings.EnableFoveated != 0) == preset.foveated;
}

void ScreenSpaceShadows::DrawSettings()
{
	Util::CheckboxFlag(T(TKEY("enable"), "Enable"), bendSettings.Enable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enable_tooltip"), "Enable screen-space contact shadows from the sun/moon direction."));

	ImGui::SliderInt(T(TKEY("sample_count"), "Sample Count Multiplier"), (int*)&bendSettings.SampleCount, 1, 4, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("sample_count_tooltip"), "Multiplier for shadow ray sample count. Higher values increase shadow reach at the cost of performance. Adapts to render resolution."));

	ImGui::SliderFloat(T(TKEY("surface_thickness"), "Surface Thickness"), &bendSettings.SurfaceThickness, 0.005f, 0.05f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("surface_thickness_tooltip"), "Assumed thickness of surfaces for shadow detection. Lower values produce thinner, more precise shadows."));

	ImGui::SliderFloat(T(TKEY("bilinear_threshold"), "Bilinear Threshold"), &bendSettings.BilinearThreshold, 0.02f, 1.0f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("bilinear_threshold_tooltip"), "Depth threshold for edge detection during bilinear interpolation. Higher values smooth more aggressively across edges."));

	ImGui::SliderFloat(T(TKEY("shadow_contrast"), "Shadow Contrast"), &bendSettings.ShadowContrast, 0.0f, 4.0f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("shadow_contrast_tooltip"), "Contrast boost for the shadow transition. Higher values produce harder shadow edges."));

	if (globals::game::isVR) {
		DrawStereoToggles();
		DrawFoveatedToggle();
	}

	DrawLocalContactSettings();
}

void ScreenSpaceShadows::DrawLocalContactSettings()
{
	const auto tooltip = [](const char* a_text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_text);
	};

	ImGui::SeparatorText(T(TKEY("local_contact_header"), "Local Light Contact Shadows"));
	ImGui::Checkbox(T(TKEY("local_contact_enable"), "Enable Local Light Contact Shadows"), &localContact.LocalContactEnable);
	tooltip(T(TKEY("local_contact_enable_tooltip"), "Traces the depth buffer toward nearby lights to darken them with small contact detail. Needs Light Limit Fix. Costs GPU time."));

	Util::DisableGuard disable(!localContact.LocalContactEnable);
	ImGui::SliderFloat(T(TKEY("local_contact_strength"), "Strength"), &localContact.LocalContactStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::Checkbox(T(TKEY("local_contact_water"), "Shadow Light Highlights on Water"), &localContact.LocalContactWater);
	tooltip(T(TKEY("local_contact_water_tooltip"), "Also hides the highlights of lights on water where something nearby blocks them. Traced for each water pixel, so it costs extra GPU time on lit water."));
	ImGui::Checkbox(T(TKEY("local_contact_particle_lights"), "Include Particle Lights"), &localContact.LocalContactParticleLights);
	tooltip(T(TKEY("local_contact_particle_lights_tooltip"), "Also traces toward particle lights such as magic. They move and flicker, so their shadows can be less steady."));
	ImGui::Checkbox(T(TKEY("local_contact_carried_lights"), "Include Carried Lights"), &localContact.LocalContactCarriedLights);
	tooltip(T(TKEY("local_contact_carried_lights_tooltip"), "Also traces toward lights the player carries, such as torches. The player's body can then cast shadows close to it."));
}

void ScreenSpaceShadows::InvalidateRaymarchShaders()
{
	pendingRaymarchShaders.Cancel();
	raymarchShaders.clear();
	raymarchRightShaders.clear();
}

void ScreenSpaceShadows::ClearShaderCache()
{
	raymarchInvalidateRequested = true;
	stereoSyncInvalidateRequested = true;
	localContactInvalidateRequested = true;
}

bool ScreenSpaceShadows::LocalContactStereoSyncActive() const
{
	return globals::game::isVR && enableStereoSync;
}

bool ScreenSpaceShadows::LocalContactShadersReady()
{
	if (localContactInvalidateRequested.exchange(false)) {
		pendingLocalContactShader.Cancel();
		localContactShader = nullptr;
		localContactBlurShader = nullptr;
		localContactSyncShader = nullptr;
		localContactFailureGeneration = UINT64_MAX;
	}
	pendingLocalContactShader.Publish();
	if (localContactShader && localContactBlurShader && (localContactSyncShader || !LocalContactStereoSyncActive()))
		return true;
	if (pendingLocalContactShader.Pending())
		return false;

	// Nothing queued and a shader missing: first use, an invalidation, or a failed compile. Retry a failure only
	// after the compile failure memo has been cleared (any shader or include edit); otherwise the pass stays off.
	const auto failureGeneration = Util::GetShaderCompileFailureGeneration();
	if (failureGeneration != localContactFailureGeneration) {
		localContactFailureGeneration = failureGeneration;
		Util::AsyncShaderSet::Defines defines;
		// TERRAIN_BLENDING switches DepthTexture to R32_FLOAT, as in GetComputeRaymarch.
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", "" });
		static constexpr auto path = L"Data\\Shaders\\ScreenSpaceShadows\\LocalContactCS.hlsl";
		pendingLocalContactShader.Add<ID3D11ComputeShader>(localContactShader, path, defines);
		defines.push_back({ "BLUR", "" });
		pendingLocalContactShader.Add<ID3D11ComputeShader>(localContactBlurShader, path, defines);
		if (globals::game::isVR) {
			defines.back() = { "STEREO_SYNC", "" };
			defines.push_back({ "FRAMEBUFFER", "" });
			pendingLocalContactShader.Add<ID3D11ComputeShader>(localContactSyncShader, path, std::move(defines));
		}
	}
	return false;
}

void ScreenSpaceShadows::GatherContactLights(LocalContactCB& a_data)
{
	const auto& llf = globals::features::lightLimitFix;
	const uint32_t eyeCount = Util::EyeCount();
	float frustums[2][6][4];
	for (uint32_t eye = 0; eye < eyeCount; ++eye)
		Util::ComputeCameraRelativeFrustumPlanes(frustums[eye], globals::game::frameBufferCached.GetCameraViewProj(eye));
	const auto inView = [&](const float3& a_position, float a_radius) {
		for (uint32_t eye = 0; eye < eyeCount; ++eye) {
			const auto offset = llf.eyePositionCached[0] - llf.eyePositionCached[eye];
			const float3 position = a_position + float3{ offset.x, offset.y, offset.z };
			if (std::ranges::all_of(frustums[eye], [&](const auto& plane) { return position.Dot({ plane[0], plane[1], plane[2] }) - plane[3] >= -a_radius; }))
				return true;
		}
		return false;
	};

	struct Candidate
	{
		const LightLimitFix::ContactLight* light;
		float distance;
	};
	static std::vector<Candidate> candidates;
	candidates.clear();
	for (const auto& light : llf.contactLights)
		candidates.push_back({ &light, light.position.Length() });

	// With more lights than fit, fade the farthest ones out before they are dropped. Lights out of view count too, so
	// that turning the camera does not change the fade.
	float cutoff = FLT_MAX;
	if (candidates.size() > MAX_CONTACT_LIGHTS) {
		std::ranges::nth_element(candidates, candidates.begin() + MAX_CONTACT_LIGHTS, {}, &Candidate::distance);
		cutoff = candidates[MAX_CONTACT_LIGHTS].distance;
		candidates.resize(MAX_CONTACT_LIGHTS);
	}
	// Rays are dealt out in list order, and the engine reorders its lights. Their positions give an order that stays put.
	std::ranges::sort(candidates, {}, [](const Candidate& candidate) {
		const auto& position = candidate.light->position;
		return std::tuple(position.x, position.y, position.z);
	});
	for (const auto& [light, distance] : candidates) {
		const float range = CONTACT_RANGE * light->radius;
		if (distance - range >= CONTACT_MAX_DISTANCE || !inView(light->position, range))
			continue;
		auto& entry = a_data.Lights[a_data.LightCount++];
		entry.Position = light->position;
		entry.InvRange = 1.0f / range;
		entry.Intensity = light->intensity;
		entry.Strength = std::clamp(4.0f * (1.0f - distance / cutoff), 0.0f, 1.0f);
		entry.Radius = light->radius;
	}
}

ID3D11ShaderResourceView* ScreenSpaceShadows::DrawLocalContactShadows()
{
	if (!LocalContactShadersReady() || !globals::features::lightLimitFix.GetClusterViews()[0])
		return nullptr;

	CS_GPU_PASS("ScreenSpaceShadows::LocalContact");

	LocalContactCB data{};
	GatherContactLights(data);
	auto context = globals::d3d::context;
	if (!data.LightCount) {
		// Stays bound, so GetLocalContactFaceShadow does not switch off for the lights that are not traced.
		static constexpr float kUnoccluded[4]{};
		context->ClearUnorderedAccessViewFloat(localContactTexture->uav.get(), kUnoccluded);
		return localContactTexture->srv.get();
	}

	// Packed: in VR both eyes side by side.
	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	const uint32_t sizeX = std::min(((uint32_t)renderSize.x + 1u) / 2u, localContactTexture->desc.Width);
	const uint32_t sizeY = std::min(((uint32_t)renderSize.y + 1u) / 2u, localContactTexture->desc.Height);
	data.OutputSize[0] = (float)sizeX;
	data.OutputSize[1] = (float)sizeY;
	data.Strength = localContact.LocalContactStrength;
	localContactCB->Update(data);

	ID3D11Buffer* frameBuffer = *globals::game::perFrame.get();
	context->CSSetConstantBuffers(12, 1, &frameBuffer);
	globals::state->BindSharedDataCS(context, true);
	auto* buffer = localContactCB->CB();
	context->CSSetConstantBuffers(1, 1, &buffer);
	auto* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	context->CSSetShaderResources(0, 1, &depthSRV);

	const auto dispatch = [&](ID3D11ComputeShader* a_shader, const Texture2D* a_input, const Texture2D& a_output, uint32_t a_width, uint32_t a_height) {
		// The output goes first: it may still be bound as the input of the pass before.
		auto* uav = a_output.uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		auto* inputSRV = a_input ? a_input->srv.get() : nullptr;
		context->CSSetShaderResources(1, 1, &inputSRV);
		context->CSSetShader(a_shader, nullptr, 0);
		context->Dispatch((a_width + 7) / 8, (a_height + 7) / 8, 1);
	};
	dispatch(localContactShader.get(), nullptr, *localContactTraceTexture, (sizeX + 1) / 2, (sizeY + 1) / 2);
	dispatch(localContactBlurShader.get(), localContactTraceTexture.get(), *localContactTexture, sizeX, sizeY);
	const bool stereoSync = LocalContactStereoSyncActive();
	if (stereoSync)
		dispatch(localContactSyncShader.get(), localContactTexture.get(), *localContactSyncTexture, sizeX, sizeY);

	ID3D11ShaderResourceView* nullViews[2]{};
	context->CSSetShaderResources(0, 2, nullViews);
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(1, 1, &nullBuffer);

	return (stereoSync ? localContactSyncTexture : localContactTexture)->srv.get();
}

void ScreenSpaceShadows::CreateLocalContactTextures()
{
	// Occlusion and view depth (see LocalContactCS.hlsl).
	D3D11_TEXTURE2D_DESC texDesc = screenSpaceShadowsTexture->desc;
	texDesc.Width = (texDesc.Width + 1u) / 2u;
	texDesc.Height = (texDesc.Height + 1u) / 2u;
	texDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D };
	srvDesc.Texture2D.MipLevels = 1;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D };

	auto create = [&](const char* name) {
		auto texture = std::make_unique<Texture2D>(texDesc, name);
		texture->CreateSRV(srvDesc);
		texture->CreateUAV(uavDesc);
		return texture;
	};
	localContactTexture = create("SSS::LocalContact");
	if (globals::game::isVR)
		localContactSyncTexture = create("SSS::LocalContactSync");
	texDesc.Width = (texDesc.Width + 1u) / 2u;
	texDesc.Height = (texDesc.Height + 1u) / 2u;
	localContactTraceTexture = create("SSS::LocalContactTrace");
}

uint ScreenSpaceShadows::GetScaledSampleCount()
{
	if (globals::game::isVR) {
		// In VR, SAMPLE_COUNT is a pixel-space ray length that is FOV-driven, not resolution-driven.
		// Resolution-scaling produced 2-8x excess samples at VR resolutions with no quality benefit.
		// WAVE_SIZE (64) alignment is required for correct Bend READ_COUNT computation.
		return bendSettings.SampleCount * 64;
	}

	float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);

	// Scale sample count based on both dimensions relative to 1920x1080 reference
	float2 referenceRes = { 1920.0f, 1080.0f };
	float referenceArea = referenceRes.x * referenceRes.y;
	float currentArea = renderSize.x * renderSize.y;
	float areaScale = std::sqrt(currentArea / referenceArea);
	uint scaledSampleCount = static_cast<uint>(std::round(std::clamp(bendSettings.SampleCount, 1u, 4u) * 60 * areaScale));

	// Quantize to steps of 8 to prevent frequent recompilation from small DRS oscillations
	scaledSampleCount = ((scaledSampleCount + 7u) / 8u) * 8u;
	scaledSampleCount = std::max(scaledSampleCount, 8u);

	return scaledSampleCount;
}

ID3D11ComputeShader* ScreenSpaceShadows::GetComputeRaymarch()
{
	return GetComputeRaymarchVariant(false);
}

ID3D11ComputeShader* ScreenSpaceShadows::GetComputeRaymarchVariant(bool a_right)
{
	if (raymarchInvalidateRequested.exchange(false))
		InvalidateRaymarchShaders();
	pendingRaymarchShaders.Publish();
	// With nothing queued, a null variant is a failed compile. Retry those once the compile failure
	// memo has been cleared, which the file watcher does on any shader or include edit.
	if (!pendingRaymarchShaders.Pending()) {
		const auto failureGeneration = Util::GetShaderCompileFailureGeneration();
		if (failureGeneration != raymarchFailureGeneration) {
			raymarchFailureGeneration = failureGeneration;
			std::erase_if(raymarchShaders, [](const auto& entry) { return !entry.second; });
			std::erase_if(raymarchRightShaders, [](const auto& entry) { return !entry.second; });
		}
	}
	const uint scaledSampleCount = GetScaledSampleCount();
	auto& shaders = a_right ? raymarchRightShaders : raymarchShaders;
	const auto [slot, inserted] = shaders.try_emplace(scaledSampleCount);
	if (inserted) {
		const auto& sampleCount = raymarchSampleCountText.try_emplace(scaledSampleCount, std::format("{}", scaledSampleCount)).first->second;
		Util::AsyncShaderSet::Defines defines{ { "SAMPLE_COUNT", sampleCount.c_str() } };
		if (a_right)
			defines.push_back({ "RIGHT", "" });
		// TERRAIN_BLENDING flips DepthTexture's HLSL type from `Texture2D<unorm float>`
		// (R24_UNORM_X8_TYPELESS game depth) to `Texture2D<float>` (R32_FLOAT blendedDepth).
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", "" });
		pendingRaymarchShaders.Add<ID3D11ComputeShader>(slot->second, L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", std::move(defines));
	}
	if (slot->second)
		return slot->second.get();

	ID3D11ComputeShader* closest = nullptr;
	uint distance = UINT_MAX;
	for (const auto& [count, shader] : shaders) {
		const uint delta = count > scaledSampleCount ? count - scaledSampleCount : scaledSampleCount - count;
		if (shader && delta < distance) {
			closest = shader.get();
			distance = delta;
		}
	}
	return closest;
}

ID3D11ComputeShader* ScreenSpaceShadows::GetComputeRaymarchRight()
{
	return GetComputeRaymarchVariant(true);
}

void ScreenSpaceShadows::DrawShadows()
{
	ZoneScopedS(8);
	CS_GPU_PASS("ScreenSpaceShadows::DrawShadows");

	auto context = globals::d3d::context;

	auto smState = globals::game::smState;
	auto accumulator = *globals::game::currentAccumulator.get();
	if (!smState || !accumulator)
		return;

	// Other accumulators carry a non-ShadowSceneNode value here, as LightLimitFix's inWorld check assumes.
	const auto* scene = accumulator->GetRuntimeData().activeShadowSceneNode;
	if (scene != smState->shadowSceneNode[0])
		return;

	const auto* sunLight = scene->GetRuntimeData().sunLight;
	auto dirLight = sunLight ? skyrim_cast<RE::NiDirectionalLight*>(sunLight->light.get()) : nullptr;
	if (!dirLight)
		return;

	auto* raymarch = GetComputeRaymarch();
	if (!raymarch) {
		if (globals::game::isVR)
			GetComputeRaymarchRight();
		return;
	}

	auto& directionNi = dirLight->GetWorldDirection();
	float3 light = { directionNi.x, directionNi.y, directionNi.z };
	light.Normalize();
	float4 lightProjection = float4(-light.x, -light.y, -light.z, 0.0f);

	// Helper lambda to calculate light projection for a given eye
	auto CalculateLightProjection = [&](uint32_t eyeIndex = 0) -> std::array<float, 4> {
		auto viewProjMat = globals::game::frameBufferCached.GetCameraViewProj(eyeIndex).Transpose();
		auto projectedLight = DirectX::SimpleMath::Vector4::Transform(lightProjection, viewProjMat);
		return { projectedLight.x, projectedLight.y, projectedLight.z, projectedLight.w };
	};

	auto lightProjectionF = CalculateLightProjection(0);

	float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	int viewportSize[2] = { (int)renderSize.x, (int)renderSize.y };

	if (globals::game::isVR)
		viewportSize[0] /= 2;

	const FoveatedShadowState foveatedState = ResolveFoveatedShadowState(bendSettings);

	float2 nativeEndSplitDistances{};
	const bool limitToNativeShadows = globals::features::lodShadows.ReplacesTerrainShadows();
	if (limitToNativeShadows) {
		if (const auto* shadowLight = scene->GetRuntimeData().sunShadowDirLight) {
			const auto& shadowData = shadowLight->GetShadowDirectionalLightRuntimeData();
			nativeEndSplitDistances = float2{ shadowData.endSplitDistances[0], shadowData.endSplitDistances[1] };
		}
	}

	// Setup common render state.
	// SSS always uses 24/32-bit depth, never the R16_UNORM half-precision path.
	// With TerrainBlending loaded the SRV is R32_FLOAT (blendedDepthTexture);
	// without it, the game's kPOST_ZPREPASS_COPY (R24_UNORM_X8_TYPELESS).
	// The shader's DepthTexture declaration is conditional on TERRAIN_BLENDING:
	// `<float>` for the R32_FLOAT path, `<unorm float>` for the R24_UNORM path.
	auto* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	context->CSSetShaderResources(0, 1, &depthSRV);

	auto uav = screenSpaceShadowsTexture->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	context->CSSetSamplers(0, 1, &pointBorderSampler);

	auto buffer = raymarchCB->CB();
	context->CSSetConstantBuffers(1, 1, &buffer);
	globals::state->BindSharedDataCS(context, false);

	auto viewport = globals::game::graphicsState;

	float2 dynamicRes = { viewport->GetRuntimeData().dynamicResolutionWidthRatio, viewport->GetRuntimeData().dynamicResolutionHeightRatio };

	// Shared dispatch logic for both VR and non-VR
	auto DispatchEye = [&](const char* eyeName, ID3D11ComputeShader* shader, uint32_t eyeIndex, const float* lightProj,
						   float invTexSizeX, float invTexSizeY) {
		if (!shader)
			return;

		CS_GPU_PASS_INDEXED(eyeName ? 1 + eyeIndex : 0,
			"ScreenSpaceShadows::RayMarch", "ScreenSpaceShadows::RayMarch(Left Eye)", "ScreenSpaceShadows::RayMarch(Right Eye)");

		context->CSSetShader(shader, nullptr, 0);

		int minRenderBounds[2] = { 0, 0 };
		int maxRenderBounds[2] = { viewportSize[0], viewportSize[1] };
		if (foveatedState.active) {
			const auto bounds = BuildFoveatedBounds(foveatedState, eyeIndex, 0u, static_cast<uint32_t>(viewportSize[0]), static_cast<uint32_t>(viewportSize[1]));
			if (bounds.maxX <= bounds.minX || bounds.maxY <= bounds.minY) {
				return;
			}

			minRenderBounds[0] = bounds.minX;
			minRenderBounds[1] = bounds.minY;
			maxRenderBounds[0] = bounds.maxX;
			maxRenderBounds[1] = bounds.maxY;
		}

		auto dispatchList = Bend::BuildDispatchList(const_cast<float*>(lightProj), viewportSize, minRenderBounds, maxRenderBounds);

		for (int i = 0; i < dispatchList.DispatchCount; i++) {
			auto dispatchData = dispatchList.Dispatch[i];

			{
				CS_GPU_PASS("SSS::RayMarch::DispatchEyeCB");

				RaymarchCB data{};
				data.LightCoordinate[0] = dispatchList.LightCoordinate_Shader[0];
				data.LightCoordinate[1] = dispatchList.LightCoordinate_Shader[1];
				data.LightCoordinate[2] = dispatchList.LightCoordinate_Shader[2];
				data.LightCoordinate[3] = dispatchList.LightCoordinate_Shader[3];

				data.WaveOffset[0] = dispatchData.WaveOffset_Shader[0];
				data.WaveOffset[1] = dispatchData.WaveOffset_Shader[1];

				data.FarDepthValue = globals::features::reverseZ.GetFarDepth();
				data.NearDepthValue = globals::features::reverseZ.GetNearDepth();

				data.DynamicRes = dynamicRes;
				data.FoveatedData0[0] = foveatedState.centerScale;
				data.FoveatedData0[1] = FoveatedCommon::kCenterFeather;
				data.FoveatedData0[2] = foveatedState.centerHorizontalScale;
				data.FoveatedData0[3] = foveatedState.active ? 1.0f : 0.0f;
				const auto centerOffset = foveatedState.centerOffsets[std::min<size_t>(eyeIndex, foveatedState.centerOffsets.size() - 1)];
				data.FoveatedCenterOffset[0] = centerOffset.x;
				data.FoveatedCenterOffset[1] = centerOffset.y;
				data.FoveatedCenterOffset[2] = 0.0f;
				data.FoveatedCenterOffset[3] = 0.0f;

				data.InvDepthTextureSize[0] = invTexSizeX;
				data.InvDepthTextureSize[1] = invTexSizeY;

				data.settings = bendSettings;
				data.nativeEndSplitDistances = nativeEndSplitDistances;
				data.limitToNativeShadows = limitToNativeShadows;

				raymarchCB->Update(data);
			}

			{
				CS_GPU_PASS("SSS::RayMarch::DispatchEyeSweep");
				context->Dispatch(dispatchData.WaveCount[0], dispatchData.WaveCount[1], dispatchData.WaveCount[2]);
			}
		}
	};

	float InvTexSizeX = 1.0f / (float)viewportSize[0];
	float InvTexSizeY = 1.0f / (float)viewportSize[1];

	if (!globals::game::isVR) {
		DispatchEye(nullptr, raymarch, 0, lightProjectionF.data(), InvTexSizeX, InvTexSizeY);
	} else {
		{
			CS_GPU_PASS("SSS::LeftEye");
			DispatchEye("Left Eye", raymarch, 0, lightProjectionF.data(), InvTexSizeX, InvTexSizeY);
		}

		auto lightProjectionRightF = CalculateLightProjection(1);
		{
			CS_GPU_PASS("SSS::RightEye");
			DispatchEye("Right Eye", GetComputeRaymarchRight(), 1, lightProjectionRightF.data(), InvTexSizeX, InvTexSizeY);
		}
	}

	ID3D11ShaderResourceView* views[1]{ nullptr };
	context->CSSetShaderResources(0, 1, views);

	ID3D11UnorderedAccessView* uavs[1]{ nullptr };
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11SamplerState* sampler = nullptr;
	context->CSSetSamplers(0, 1, &sampler);

	buffer = nullptr;
	context->CSSetConstantBuffers(1, 1, &buffer);
}

void ScreenSpaceShadows::DrawStereoSync()
{
	if (!globals::game::isVR || !enableStereoSync || !stereoSyncCopyTex || !stereoSyncCB)
		return;

	std::vector<std::pair<const char*, const char*>> defines{ { "VR", "" }, { "FRAMEBUFFER", "" } };
	if (globals::features::terrainBlending.loaded)
		defines.push_back({ "TERRAIN_BLENDING", "" });
	if (stereoSyncInvalidateRequested.exchange(false))
		stereoSyncCS.Reset();
	ID3D11ComputeShader* stereoCS = stereoSyncCS.Get(L"Data\\Shaders\\ScreenSpaceShadows\\StereoSyncCS.hlsl", defines, "cs_5_0");
	if (!stereoCS)
		return;

	ZoneScoped;
	CS_GPU_PASS("ScreenSpaceShadows::StereoSync");

	auto context = globals::d3d::context;

	float2 resolution = Util::ConvertToDynamic(globals::state->screenSize);
	const uint32_t frameWidth = static_cast<uint32_t>(resolution.x);
	const uint32_t frameHeight = static_cast<uint32_t>(resolution.y);
	const FoveatedShadowState foveatedState = ResolveFoveatedShadowState(bendSettings);
	if (frameWidth == 0 || frameHeight == 0)
		return;

	const bool foveatedStereoSync = foveatedState.active && frameWidth > 1;
	std::array<FoveatedCommon::DispatchBounds, 2> syncBounds{};
	if (foveatedStereoSync) {
		const uint32_t eyeWidth = frameWidth >> 1;
		syncBounds[0] = BuildFoveatedBounds(foveatedState, 0, 0, eyeWidth, frameHeight);
		syncBounds[1] = BuildFoveatedBounds(foveatedState, 1, eyeWidth, frameWidth, frameHeight);
	} else {
		syncBounds[0].minX = 0;
		syncBounds[0].minY = 0;
		syncBounds[0].maxX = static_cast<int>(frameWidth);
		syncBounds[0].maxY = static_cast<int>(frameHeight);
	}

	auto ForEachSyncBounds = [&](auto&& a_fn) {
		a_fn(syncBounds[0], 0u);
		if (foveatedStereoSync)
			a_fn(syncBounds[1], 1u);
	};

	auto CopyStereoSyncSource = [&] {
		if (!foveatedStereoSync || !stereoSyncCopyTex->uav) {
			context->CopyResource(stereoSyncCopyTex->resource.get(), screenSpaceShadowsTexture->resource.get());
			return;
		}

		const FLOAT white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		context->ClearUnorderedAccessViewFloat(stereoSyncCopyTex->uav.get(), white);
		ForEachSyncBounds([&](const FoveatedCommon::DispatchBounds& bounds, uint32_t) {
			if (bounds.maxX <= bounds.minX || bounds.maxY <= bounds.minY)
				return;

			D3D11_BOX srcBox{
				static_cast<UINT>(bounds.minX),
				static_cast<UINT>(bounds.minY),
				0u,
				static_cast<UINT>(bounds.maxX),
				static_cast<UINT>(bounds.maxY),
				1u
			};
			context->CopySubresourceRegion(
				stereoSyncCopyTex->resource.get(),
				0,
				srcBox.left,
				srcBox.top,
				0,
				screenSpaceShadowsTexture->resource.get(),
				0,
				&srcBox);
		});
	};

	CopyStereoSyncSource();

	// Same 24/32-bit depth path as the raymarch — SrcDepthTexture's HLSL type is
	// conditional on TERRAIN_BLENDING via the define passed at compile time below.
	auto* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	ID3D11ShaderResourceView* srvs[2]{ depthSRV, stereoSyncCopyTex->srv.get() };
	ID3D11UnorderedAccessView* uavs[1]{ screenSpaceShadowsTexture->uav.get() };

	globals::state->BindSharedDataCS(context, false);
	context->CSSetShaderResources(0, 2, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetShader(stereoCS, nullptr, 0);

	auto DispatchSyncBounds = [&](const FoveatedCommon::DispatchBounds& bounds, uint32_t eyeIndex) {
		if (bounds.maxX <= bounds.minX || bounds.maxY <= bounds.minY)
			return;

		const uint32_t dispatchWidth = static_cast<uint32_t>(bounds.maxX - bounds.minX);
		const uint32_t dispatchHeight = static_cast<uint32_t>(bounds.maxY - bounds.minY);
		if (dispatchWidth == 0 || dispatchHeight == 0)
			return;

		StereoSyncCB cbData{};
		cbData.FrameDim[0] = resolution.x;
		cbData.FrameDim[1] = resolution.y;
		cbData.RcpFrameDim[0] = 1.0f / resolution.x;
		cbData.RcpFrameDim[1] = 1.0f / resolution.y;
		cbData.DispatchBase[0] = static_cast<float>(bounds.minX);
		cbData.DispatchBase[1] = static_cast<float>(bounds.minY);
		cbData.DispatchExtent[0] = static_cast<float>(dispatchWidth);
		cbData.DispatchExtent[1] = static_cast<float>(dispatchHeight);
		cbData.FoveatedData0[0] = foveatedState.centerScale;
		cbData.FoveatedData0[1] = FoveatedCommon::kCenterFeather;
		cbData.FoveatedData0[2] = foveatedState.centerHorizontalScale;
		cbData.FoveatedData0[3] = foveatedState.active ? 1.0f : 0.0f;
		const auto centerOffset = foveatedState.centerOffsets[std::min<size_t>(eyeIndex, foveatedState.centerOffsets.size() - 1)];
		cbData.FoveatedCenterOffset[0] = centerOffset.x;
		cbData.FoveatedCenterOffset[1] = centerOffset.y;
		cbData.FoveatedCenterOffset[2] = 0.0f;
		cbData.FoveatedCenterOffset[3] = 0.0f;

		stereoSyncCB->Update(cbData);
		auto cbPtr = stereoSyncCB->CB();
		context->CSSetConstantBuffers(1, 1, &cbPtr);

		const uint32_t groupsX = (dispatchWidth + 7u) / 8u;
		const uint32_t groupsY = (dispatchHeight + 7u) / 8u;
		context->Dispatch(groupsX, groupsY, 1);
	};

	ForEachSyncBounds(DispatchSyncBounds);

	srvs[0] = nullptr;
	srvs[1] = nullptr;
	uavs[0] = nullptr;
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetShaderResources(0, 2, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetConstantBuffers(1, 1, &nullBuffer);
	context->CSSetShader(nullptr, nullptr, 0);
}

void ScreenSpaceShadows::PostPrepass()
{
	auto context = globals::d3d::context;

	// Traced visibility already includes contact shadows. Grass and distant trees still
	// read t45, so leave a neutral factor there to avoid reusing a previous frame's shadows.
	const bool traced = globals::features::dx12Control.ReplacesShadowMaps();
	if (!traced || !neutralMask) {
		constexpr float white[4] = { 1, 1, 1, 1 };
		CS_GPU_PASS("ScreenSpaceShadows::Clear");
		context->ClearUnorderedAccessViewFloat(screenSpaceShadowsTexture->uav.get(), white);
	}
	neutralMask = traced;

	if (auto sky = globals::game::sky; !traced && sky && bendSettings.Enable && sky->mode.get() == RE::Sky::Mode::kFull) {
		DrawShadows();
		DrawStereoSync();
	}

	auto view = screenSpaceShadowsTexture->srv.get();
	context->PSSetShaderResources(45, 1, &view);

	// Unbound while off: GetLocalContactShadow sees zero dimensions and skips its loads.
	ID3D11ShaderResourceView* localView = !traced && localContact.LocalContactEnable ? DrawLocalContactShadows() : nullptr;
	context->PSSetShaderResources(kLocalContactSlot, 1, &localView);
}

void ScreenSpaceShadows::LoadSettings(json& o_json)
{
	bendSettings = o_json;
	// Absent key resets to the default, so an older blob can't pin a stale state.
	enableStereoSync = o_json.value("EnableStereoSync", true);
	localContact = o_json;
	LocalContact::Sanitize(localContact);
}

void ScreenSpaceShadows::MigrateLegacySettings(json& a_config) const
{
	LocalContact::MigrateLightLimitFixSettings(a_config);
}

void ScreenSpaceShadows::SaveSettings(json& o_json)
{
	o_json = bendSettings;
	o_json["EnableStereoSync"] = enableStereoSync;
	o_json.update(json(localContact));
}

void ScreenSpaceShadows::RestoreDefaultSettings()
{
	bendSettings = {};
	enableStereoSync = true;
	localContact = {};
}

bool ScreenSpaceShadows::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

void ScreenSpaceShadows::SetupResources()
{
	raymarchCB = new ConstantBuffer(ConstantBufferDesc<RaymarchCB>(), "SSS::RaymarchCB");
	localContactCB = new ConstantBuffer(ConstantBufferDesc<LocalContactCB>(), "SSS::LocalContactCB");

	if (globals::game::isVR) {
		stereoSyncCB = new ConstantBuffer(ConstantBufferDesc<StereoSyncCB>(), "SSS::StereoSyncCB");
	}

	{
		auto device = globals::d3d::device;

		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		const float farDepth = globals::features::reverseZ.GetFarDepth();
		samplerDesc.BorderColor[0] = farDepth;
		samplerDesc.BorderColor[1] = farDepth;
		samplerDesc.BorderColor[2] = farDepth;
		samplerDesc.BorderColor[3] = farDepth;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &pointBorderSampler));
		Util::SetResourceName(pointBorderSampler, "SSS::PointBorderSampler");
	}

	{
		auto renderer = globals::game::renderer;
		auto shadowMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};

		shadowMask.texture->GetDesc(Util::AsW32(&texDesc));
		shadowMask.SRV->GetDesc(Util::AsW32(&srvDesc));

		// Store normal front-facing visibility and the reversed depth-offset
		// visibility used by back-facing SSS/transmission receivers.
		texDesc.Format = DXGI_FORMAT_R8G8_UNORM;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		srvDesc.Format = texDesc.Format;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};
		neutralMask = false;
		screenSpaceShadowsTexture = new Texture2D(texDesc, "SSS::ShadowTexture");
		screenSpaceShadowsTexture->CreateSRV(srvDesc);
		screenSpaceShadowsTexture->CreateUAV(uavDesc);

		if (globals::game::isVR) {
			stereoSyncCopyTex = new Texture2D(texDesc, "SSS::StereoSyncCopy");
			stereoSyncCopyTex->CreateSRV(srvDesc);
			stereoSyncCopyTex->CreateUAV(uavDesc);
		}
		CreateLocalContactTextures();
	}
}
#undef I18N_KEY_PREFIX
