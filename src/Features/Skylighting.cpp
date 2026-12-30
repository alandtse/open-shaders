#include "Skylighting.h"

#include "DX12/DX12Control.h"
#include "Deferred.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"
#include "Utils/SphericalHarmonics.h"

#include <cmath>
#include <numbers>

#define I18N_KEY_PREFIX "feature.skylighting."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Skylighting::Settings,
	EnableSkylighting,
	MaxZenith,
	MinDiffuseVisibility,
	MinSpecularVisibility,
	ProbeGridQuality,
	ProbeArrayWorldSizeCells,
	EnableIncrementalProbeUpdates,
	StableSliceCount,
	EnableReducedUpdateFrequency,
	OcclusionUpdateInterval,
	ProbeUpdateInterval)

void Skylighting::LoadSettings(json& o_json)
{
	const bool wasEnabled = settings.EnableSkylighting;
	settings = o_json;
	if (settings.EnableSkylighting != wasEnabled)
		queuedResetSkylighting = true;
	settings.MaxZenith = Util::ClampFinite(settings.MaxZenith, 0.0f, std::numbers::pi_v<float> / 2.0f, Settings{}.MaxZenith);
	settings.OcclusionUpdateInterval = std::clamp(settings.OcclusionUpdateInterval, 1u, 32u);
	settings.ProbeUpdateInterval = std::clamp(settings.ProbeUpdateInterval, settings.OcclusionUpdateInterval, 32u);
	settings.StableSliceCount = std::clamp(settings.StableSliceCount, 1u, 128u);
	settings.ProbeGridQuality = std::min(settings.ProbeGridQuality, 2u);
	settings.ProbeArrayWorldSizeCells = Util::ClampFinite(settings.ProbeArrayWorldSizeCells, Settings::kMinProbeFieldSizeCells, Settings::kMaxProbeFieldSizeCells, Settings{}.ProbeArrayWorldSizeCells);
}

void Skylighting::SaveSettings(json& o_json)
{
	o_json = settings;
}

void Skylighting::RestoreDefaultSettings()
{
	if (!settings.EnableSkylighting)
		queuedResetSkylighting = true;
	settings = {};
	ResetSkylighting();
}

void Skylighting::ResetSkylighting()
{
	queuedResetSkylighting.store(true);
}

bool Skylighting::HasProbeResources() const
{
	return texOcclusion && texOcclusion->srv && texOcclusion->dsv &&
	       texZenithOcclusion && texZenithOcclusion->srv && texZenithOcclusion->dsv &&
	       texProbeArray && texProbeArray->srv && texProbeArray->uav &&
	       texAccumFramesArray && texAccumFramesArray->uav &&
	       texProbeCoverage && texProbeCoverage->srv && texProbeCoverage->uav &&
	       texShadowBitmask && texShadowBitmask->uav &&
	       texShadowVisibility && texShadowVisibility->srv && texShadowVisibility->uav;
}

bool Skylighting::EnsureProbeVolumes()
{
	if (texProbeArray)
		return true;
	const uint frame = globals::state->frameCount;
	if (probeVolumesFailed && frame - probeVolumesFailFrame < kProbeVolumeRetryFrames)
		return false;
	try {
		CreateProbeResources(GetProbeArrayDims(activeProbeGridQuality));
	} catch (const std::exception& e) {
		logger::error("[SKYLIGHTING] Failed to create the probe volumes ({}); retrying in {} frames", e.what(), kProbeVolumeRetryFrames);
		probeVolumesFailed = true;
		probeVolumesFailFrame = frame;
		return false;
	}
	if (!texProbeArray)
		return false;
	probeVolumesFailed = false;
	ResetSkylighting();
	return true;
}

void Skylighting::ReleaseProbeVolumes()
{
	if (!texProbeArray)
		return;
	ID3D11ShaderResourceView* nullViews[4] = {};
	auto context = globals::d3d::context;
	context->PSSetShaderResources(50, 2, nullViews);
	context->PSSetShaderResources(53, 1, nullViews);
	context->VSSetShaderResources(50, 4, nullViews);
	texProbeArray.reset();
	texAccumFramesArray.reset();
	texProbeCoverage.reset();
	texShadowBitmask.reset();
	texShadowVisibility.reset();
	queuedResetSkylighting.store(true);
}

void Skylighting::ClearProbes()
{
	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* nullProbe = nullptr;
	context->PSSetShaderResources(50, 1, &nullProbe);
	context->PSSetShaderResources(53, 1, &nullProbe);

	const float unitSH[4] = { std::sqrt(4.0f * std::numbers::pi_v<float>), 0.0f, 0.0f, 0.0f };
	context->ClearUnorderedAccessViewFloat(texProbeArray->uav.get(), unitSH);

	UINT clr[4] = { 0 };
	context->ClearUnorderedAccessViewUint(texAccumFramesArray->uav.get(), clr);
	const UINT unknownCoverage[4] = { COVERAGE_UNKNOWN, COVERAGE_UNKNOWN, COVERAGE_UNKNOWN, COVERAGE_UNKNOWN };
	context->ClearUnorderedAccessViewUint(texProbeCoverage->uav.get(), unknownCoverage);
	zenithValid = false;
	zenithEyePending = false;
	const UINT litHistory[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
	context->ClearUnorderedAccessViewUint(texShadowBitmask->uav.get(), litHistory);

	float clrf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	context->ClearUnorderedAccessViewFloat(texShadowVisibility->uav.get(), clrf);

	probeDataReady = false;
	sliceCursor = 0;
	sliceCaptureMask = 0;
	forcedFullUpdateFrames = probeHistoryWarmupFrames;
	lastProbeUpdateCapture = static_cast<uint>(-1);
	lastProbeUpdateFrame = static_cast<uint>(-1);
	occlusionCaptureCorner = 0;
	nextOcclusionCorner = 0;
	lastOcclusionRenderFrame = static_cast<uint>(-1);
	// Grid bottom is stale until the next in-world buffer update, so don't cull this frame
	probeGridBottomZ = -FLT_MAX;
}

void Skylighting::DrawSettings()
{
	if (ImGui::Checkbox(T(TKEY("enabled"), "Enable Skylighting"), &settings.EnableSkylighting))
		queuedResetSkylighting = true;
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enables skylighting captures and probe updates. Turning it back on rebuilds the lighting history."));

	ImGui::SliderFloat(T(TKEY("diffuse_min_visibility"), "Diffuse Min Visibility"), &settings.MinDiffuseVisibility, 0.01f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("diffuse_min_visibility_tooltip"), "Sets the minimum diffuse skylight visibility. Lower values darken surfaces sheltered from the sky."));
	ImGui::SliderFloat(T(TKEY("specular_min_visibility"), "Specular Min Visibility"), &settings.MinSpecularVisibility, 0.01f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("specular_min_visibility_tooltip"), "Sets the minimum sky contribution to reflections. Lower values darken reflections in sheltered areas."));
	ImGui::SliderFloat(T(TKEY("probe_field_width"), "Probe Field Width (Cells)"), &settings.ProbeArrayWorldSizeCells, Settings::kMinProbeFieldSizeCells, Settings::kMaxProbeFieldSizeCells, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("probe_field_width_desc"), "Wider fields cover more ground but reduce spatial detail and increase capture cost. Changes rebuild probe history."));

	const bool performanceOptionsOpen = ImGui::TreeNodeEx(T(TKEY("performance_options"), "Performance Options"), ImGuiTreeNodeFlags_None);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("performance_options_tooltip"), "Start with update frequency, then slice count and grid size to trade lighting responsiveness and detail for speed."));
	if (performanceOptionsOpen) {
		if (ImGui::Checkbox(T(TKEY("reduced_frequency"), "Reduced Update Frequency"), &settings.EnableReducedUpdateFrequency))
			ResetSkylighting();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("reduced_frequency_tooltip"), "Allows longer capture and probe intervals while stationary. Increase an interval above 1 for savings; movement and rebuilds bypass the delays."));
		{
			auto cadenceGuard = Util::DisableGuard(!settings.EnableReducedUpdateFrequency);
			int captureInterval = static_cast<int>(settings.OcclusionUpdateInterval);
			int probeInterval = static_cast<int>(settings.ProbeUpdateInterval);
			bool cadenceChanged;
			{
				const SettingsControl::ProxyScope proxy(&settings.OcclusionUpdateInterval, 1.0f);
				cadenceChanged = ImGui::SliderInt(T(TKEY("capture_interval"), "Occlusion Capture Interval"), &captureInterval, 1, 32, "%d frames", ImGuiSliderFlags_AlwaysClamp);
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("capture_interval_tooltip"), "Minimum frames between captures while stationary. Higher values reduce work but slow lighting refresh. Requires Reduced Update Frequency."));
			{
				auto probeIntervalGuard = Util::DisableGuard(settings.EnableIncrementalProbeUpdates);
				const SettingsControl::ProxyScope proxy(&settings.ProbeUpdateInterval, 1.0f);
				cadenceChanged |= ImGui::SliderInt(T(TKEY("probe_interval"), "Full-grid Probe Interval"), &probeInterval, captureInterval, 32, "%d frames", ImGuiSliderFlags_AlwaysClamp);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("probe_interval_tooltip"), "Minimum frames between full-grid updates; fresh captures can delay updates further. Requires Reduced Update Frequency with Incremental Probe Updates off."));
			}
			if (cadenceChanged) {
				settings.OcclusionUpdateInterval = static_cast<uint>(captureInterval);
				settings.ProbeUpdateInterval = static_cast<uint>(std::max(captureInterval, probeInterval));
				ResetSkylighting();
			}
		}

		if (ImGui::Checkbox(T(TKEY("incremental_updates"), "Incremental Probe Updates"), &settings.EnableIncrementalProbeUpdates))
			ResetSkylighting();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("incremental_updates_tooltip"), "Updates part of the probe grid per capture while stationary. Movement and rebuilds update the full grid."));
		{
			auto sliceGuard = Util::DisableGuard(!settings.EnableIncrementalProbeUpdates);
			const auto maxSliceCount = GetProbeArrayDims(settings.ProbeGridQuality)[2];
			int sliceCount = static_cast<int>(std::clamp(settings.StableSliceCount, 1u, maxSliceCount));
			SettingsControl::ProxyScope proxy(&settings.StableSliceCount, 1.0f);
			proxy.CompareStoredNumber(settings.StableSliceCount);
			if (ImGui::SliderInt(T(TKEY("slice_count"), "Probe Slices per Update"), &sliceCount, 1, static_cast<int>(maxSliceCount), "%d", ImGuiSliderFlags_AlwaysClamp)) {
				settings.StableSliceCount = static_cast<uint>(sliceCount);
				ResetSkylighting();
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("incremental_tooltip"), "Lower counts reduce update work but slow field refresh. Capped at the selected grid depth; requires Incremental Probe Updates."));
		}

		const char* gridNames[] = {
			T(TKEY("probe_grid_low"), "128 x 128 x 64"),
			T(TKEY("probe_grid_medium"), "192 x 192 x 96"),
			T(TKEY("probe_grid_high"), "256 x 256 x 128")
		};
		Util::Combo(T(TKEY("probe_grid"), "Probe Grid"), &settings.ProbeGridQuality, gridNames);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("probe_grid_tooltip"), "Smaller grids reduce update work and memory use but lower spatial detail. Changing the grid rebuilds probe history."));

		ImGui::TreePop();
	}

	ImGui::Separator();

	if (Util::Button(T(TKEY("rebuild"), "Rebuild Skylighting")))
		ResetSkylighting();

	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("rebuild_tooltip"), "Clears and rebuilds skylighting history. Use after changing Max Zenith Angle to apply it throughout the field."));

	ImGui::SliderAngle(T(TKEY("max_zenith"), "Max Zenith Angle"), &settings.MaxZenith, 0, 90, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("max_zenith_tooltip"), "Smaller angles focus shadows more directly overhead. Use Rebuild Skylighting after changing this value."));
}

void Skylighting::SetupResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	{
		auto& precipitationOcclusion = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};

		precipitationOcclusion.texture->GetDesc(Util::AsW32(&texDesc));
		precipitationOcclusion.depthSRV->GetDesc(Util::AsW32(&srvDesc));
		precipitationOcclusion.views[0]->GetDesc(Util::AsW32(&dsvDesc));

		texOcclusion = new Texture2D(texDesc, "Skylighting::Occlusion");
		texOcclusion->CreateSRV(srvDesc);
		texOcclusion->CreateDSV(dsvDesc);

		texZenithOcclusion = new Texture2D(texDesc, "Skylighting::ZenithOcclusion");
		texZenithOcclusion->CreateSRV(srvDesc);
		texZenithOcclusion->CreateDSV(dsvDesc);
	}

	CreateProbeResources(GetProbeArrayDims(settings.ProbeGridQuality));
	activeProbeGridQuality = settings.ProbeGridQuality;

	ClearProbes();

	{
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;  // Use comparison filtering
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;               // Address mode (Clamp for shadow maps)
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;  // Comparison function
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, comparisonSampler.put()));
		Util::SetResourceName(comparisonSampler.get(), "Skylighting::ComparisonSampler");

		D3D11_SAMPLER_DESC wrapDesc = {};
		wrapDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		wrapDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		wrapDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		wrapDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		wrapDesc.MaxAnisotropy = 1;
		wrapDesc.MinLOD = 0;
		wrapDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&wrapDesc, linearWrapSampler.put()));
		Util::SetResourceName(linearWrapSampler.get(), "Skylighting::LinearWrapSampler");
	}

	CompileComputeShaders();
}

std::array<uint, 3> Skylighting::GetProbeArrayDims(uint quality)
{
	static constexpr std::array<std::array<uint, 3>, 3> dimensions{ { { 128, 128, 64 }, { 192, 192, 96 }, { 256, 256, 128 } } };
	return dimensions[std::min(quality, 2u)];
}

void Skylighting::CreateProbeResources(const std::array<uint, 3>& dimensions)
{
	{
		D3D11_TEXTURE3D_DESC texDesc{
			.Width = dimensions[0],
			.Height = dimensions[1],
			.Depth = dimensions[2],
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
			.Texture3D = {
				.MostDetailedMip = 0,
				.MipLevels = texDesc.MipLevels }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
			.Texture3D = {
				.MipSlice = 0,
				.FirstWSlice = 0,
				.WSize = texDesc.Depth }
		};

		auto newProbeArray = eastl::make_unique<Texture3D>(texDesc, "Skylighting::ProbeArray");
		newProbeArray->CreateSRV(srvDesc);
		newProbeArray->CreateUAV(uavDesc);

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R16_UINT;

		auto newAccumFramesArray = eastl::make_unique<Texture3D>(texDesc, "Skylighting::AccumFramesArray");
		newAccumFramesArray->CreateSRV(srvDesc);
		newAccumFramesArray->CreateUAV(uavDesc);

		auto newProbeCoverage = eastl::make_unique<Texture3D>(texDesc, "Skylighting::ProbeCoverage");
		newProbeCoverage->CreateSRV(srvDesc);
		newProbeCoverage->CreateUAV(uavDesc);

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R32_UINT;

		auto newShadowBitmask = eastl::make_unique<Texture3D>(texDesc, "Skylighting::ShadowBitmask");
		newShadowBitmask->CreateSRV(srvDesc);
		newShadowBitmask->CreateUAV(uavDesc);

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R8_UNORM;

		auto newShadowVisibility = eastl::make_unique<Texture3D>(texDesc, "Skylighting::ShadowVisibility");
		newShadowVisibility->CreateSRV(srvDesc);
		newShadowVisibility->CreateUAV(uavDesc);

		texProbeArray = std::move(newProbeArray);
		texAccumFramesArray = std::move(newAccumFramesArray);
		texProbeCoverage = std::move(newProbeCoverage);
		texShadowBitmask = std::move(newShadowBitmask);
		texShadowVisibility = std::move(newShadowVisibility);
		std::copy(dimensions.begin(), dimensions.end(), probeArrayDims);
	}
}

void Skylighting::ApplyProbeGrid()
{
	if (!texProbeArray || settings.ProbeGridQuality == activeProbeGridQuality)
		return;

	try {
		CreateProbeResources(GetProbeArrayDims(settings.ProbeGridQuality));
		activeProbeGridQuality = settings.ProbeGridQuality;
		ResetSkylighting();
	} catch (const std::exception& error) {
		logger::error("Skylighting probe grid allocation failed; retaining the active grid: {}", error.what());
		settings.ProbeGridQuality = activeProbeGridQuality;
	}
}

void Skylighting::ClearShaderCache()
{
	Util::ClearShaders<ID3D11ComputeShader>({ probeUpdateCompute, occlusionOnlyProbeUpdateCompute });

	CompileComputeShaders();
	ResetSkylighting();
}

void Skylighting::CompileComputeShaders()
{
	struct ShaderCompileInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* programPtr;
		std::string_view filename;
		std::vector<std::pair<const char*, const char*>> defines;
		const char* resourceName;
	};

	std::vector<ShaderCompileInfo>
		shaderInfos = {
			{ &probeUpdateCompute, "UpdateProbesCS.hlsl", {}, "Skylighting::ProbeUpdateCS" },
			{ &occlusionOnlyProbeUpdateCompute, "UpdateProbesCS.hlsl", { { "OCCLUSION_ONLY", "" } }, "Skylighting::OcclusionOnlyProbeUpdateCS" },
		};

	for (auto& info : shaderInfos) {
		auto path = std::filesystem::path("Data\\Shaders\\Skylighting") / info.filename;
		if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), info.defines, "cs_5_0"))) {
			info.programPtr->attach(rawPtr);
			Util::SetResourceName(rawPtr, info.resourceName);
		}
	}
}

namespace
{
	/** @brief Maps a camera cell to its wrapped, non-negative slot along one probe axis. */
	uint WrapProbeOrigin(float a_cell, uint a_dim)
	{
		const int dim = static_cast<int>(a_dim);
		return static_cast<uint>(((static_cast<int>(a_cell) - dim / 2) % dim + dim) % dim);
	}
}

float3 Skylighting::GetProbeCellSize() const
{
	return { occlusionDistance / probeArrayDims[0], occlusionDistance / probeArrayDims[1], occlusionDistance * .5f / probeArrayDims[2] };
}

float3 Skylighting::GetProbeCell(float3 eyePosition) const
{
	const auto cellID = eyePosition / GetProbeCellSize();
	return { round(cellID.x), round(cellID.y), round(cellID.z) };
}

Skylighting::SkylightingCB Skylighting::BuildBufferData(const float3& a_eyePos) const
{
	const auto cellID = GetProbeCell(a_eyePos);

	return {
		.OcclusionViewProj = OcclusionTransform,
		.ZenithViewProj = ZenithTransform,
		.OcclusionSHBasis4Pi = OcclusionSHBasis4Pi,
		.PosOffset = cellID * GetProbeCellSize() - a_eyePos,
		.ArrayOrigin = {
			WrapProbeOrigin(cellID.x, probeArrayDims[0]),
			WrapProbeOrigin(cellID.y, probeArrayDims[1]),
			WrapProbeOrigin(cellID.z, probeArrayDims[2]) },
		// A pending capture was taken from this frame's eye
		.ZenithOffset = zenithEyePending ? float3{} : a_eyePos - zenithEyePos,
		// False once Skylighting is switched off live: its capture is no longer bound for the shaders that read it
		.ZenithValid = loaded && (zenithValid || zenithEyePending),
		.MinDiffuseVisibility = settings.MinDiffuseVisibility,
		.MinSpecularVisibility = settings.MinSpecularVisibility,
		.ProbeDataReady = probeDataReady && HasProbeResources() && !queuedResetSkylighting.load(),
		.ShadowDataAvailable = HasShadowData(),
		.ArrayDims = { probeArrayDims[0], probeArrayDims[1], probeArrayDims[2] },
		.ProbeArrayWorldSize = occlusionDistance,
		.Enabled = settings.EnableSkylighting,
		.AccumulateOcclusion = !zenithFrame,
		.SliceStart = 0,
		.SliceCount = probeArrayDims[2]
	};
}

Skylighting::SkylightingCB Skylighting::GetCommonBufferData(bool a_inWorld)
{
	ApplyProbeGrid();

	if (!a_inWorld)
		return Skylighting::SkylightingCB{};

	if (globals::state->isMapMenuOpen)
		return Skylighting::SkylightingCB{};

	auto eyePosNI = Util::GetEyePosition(0);
	auto eyePos = float3{ eyePosNI.x, eyePosNI.y, eyePosNI.z };

	if (zenithEyePending) {
		zenithEyePos = eyePos;
		zenithValid = true;
		zenithEyePending = false;
	}

	const auto cellID = GetProbeCell(eyePos);
	float3 cellIDDiff = previousProbeCell - cellID;
	pendingProbeCell = cellID;
	const uint sliceCount = settings.EnableIncrementalProbeUpdates ? std::clamp(settings.StableSliceCount, 1u, probeArrayDims[2]) : 0u;
	if (activeSliceCount != sliceCount) {
		activeSliceCount = sliceCount;
		sliceCursor = 0;
		sliceCaptureMask = 0;
	}
	if (cellIDDiff.x != 0 || cellIDDiff.y != 0 || cellIDDiff.z != 0) {
		forcedFullUpdateFrames = std::max(forcedFullUpdateFrames, 4u);
		sliceCursor = 0;
		sliceCaptureMask = 0;
	}
	dispatchSliceStart = 0;
	dispatchSliceCount = probeArrayDims[2];
	if (settings.EnableIncrementalProbeUpdates && forcedFullUpdateFrames == 0) {
		dispatchSliceStart = sliceCursor;
		dispatchSliceCount = std::min(sliceCount, probeArrayDims[2] - sliceCursor);
	}
	probeGridBottomZ = (cellID.z - probeArrayDims[2] * .5f) * GetProbeCellSize().z;

	auto data = BuildBufferData(eyePos);
	data.ValidMargin[0] = (int)cellIDDiff.x;
	data.ValidMargin[1] = (int)cellIDDiff.y;
	data.ValidMargin[2] = (int)cellIDDiff.z;
	data.SliceStart = dispatchSliceStart;
	data.SliceCount = dispatchSliceCount;
	return data;
}

bool Skylighting::HasShadowData() const
{
	auto* renderer = globals::game::renderer;
	auto* deferred = globals::deferred;
	auto* shaderManager = globals::game::smState;
	if (!renderer || !deferred || !shaderManager || !globals::state->HasDirectionalShadows() ||
		globals::features::dx12Control.ReplacesShadowMaps() ||
		!deferred->directionalShadowLights || !deferred->directionalShadowLights->srv)
		return false;

	auto shadowScene = shaderManager->shadowSceneNode[0];
	if (!shadowScene || !shadowScene->GetRuntimeData().sunShadowDirLight)
		return false;

	auto* shadowDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM].depthSRV;
	if (!shadowDepth)
		return false;
	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	Util::AsReal(shadowDepth)->GetDesc(&desc);
	return desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY && desc.Texture2DArray.ArraySize >= 2;
}

std::array<ID3D11ShaderResourceView*, 4> Skylighting::GetProbeSRVs() const
{
	return {
		probeDataReady && texProbeArray ? texProbeArray->srv.get() : nullptr,
		texProbeCoverage ? texProbeCoverage->srv.get() : nullptr,
		texZenithOcclusion ? texZenithOcclusion->srv.get() : nullptr,
		!probeDataReady || Util::IsInterior() || !texShadowVisibility ? nullptr : texShadowVisibility->srv.get()
	};
}

void Skylighting::BindProbeResources(ID3D11DeviceContext* a_context)
{
	if (!a_context)
		return;
	const auto srvs = GetProbeSRVs();
	a_context->PSSetShaderResources(50, (uint)srvs.size(), srvs.data());
}

void Skylighting::Prepass()
{
	if (!settings.EnableSkylighting) {
		ID3D11ShaderResourceView* nullProbe = nullptr;
		globals::d3d::context->PSSetShaderResources(50, 1, &nullProbe);
		globals::d3d::context->PSSetShaderResources(53, 1, &nullProbe);
		globals::state->UpdateFeatureData(true);
		return;
	}

	// Shaders return unit SH inside interior cells (SharedData::InInterior), so the probe volumes are freed after a
	// short stay indoors and recreated, cleared and rebuilt on the first exterior frame.
	const bool interiorCell = Util::IsInterior();
	interiorFrames = interiorCell ? interiorFrames + 1 : 0;
	if (interiorFrames > kReleaseInteriorFrames)
		ReleaseProbeVolumes();
	else if (!interiorCell)
		EnsureProbeVolumes();

	if (globals::state->isMapMenuOpen || !HasProbeResources())
		return;

	auto context = globals::d3d::context;
	const bool interior = Util::IsInterior();
	if (queuedResetSkylighting.exchange(false))
		ClearProbes();

	if (!previousInteriorState || *previousInteriorState != interior) {
		ClearProbes();
		previousInteriorState = interior;
	}

	const bool shadowDataAvailable = !interior && HasShadowData();
	if (shadowDataAvailable && !previousShadowDataAvailable) {
		// A resource outage must not expose shadow history from before the outage.
		ID3D11ShaderResourceView* nullShadow = nullptr;
		context->PSSetShaderResources(53, 1, &nullShadow);
		const UINT litHistory[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		context->ClearUnorderedAccessViewUint(texShadowBitmask->uav.get(), litHistory);
		const float litVisibility[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		context->ClearUnorderedAccessViewFloat(texShadowVisibility->uav.get(), litVisibility);
	}
	previousShadowDataAvailable = shadowDataAvailable;

	if (interior)
		RenderOcclusion();

	globals::state->UpdateFeatureData(true);

	auto* updateShader = interior ? occlusionOnlyProbeUpdateCompute.get() : probeUpdateCompute.get();
	if (!updateShader || !comparisonSampler) {
		probeDataReady = false;
		globals::state->UpdateFeatureData(true);
	}
	const uint probeInterval = std::max(settings.OcclusionUpdateInterval, settings.ProbeUpdateInterval);
	const bool probeUpdateDue = !settings.EnableReducedUpdateFrequency || forcedFullUpdateFrames > 0 ||
	                            settings.EnableIncrementalProbeUpdates || globals::state->frameCount - lastProbeUpdateFrame >= probeInterval;
	if (updateShader && comparisonSampler && probeUpdateDue && lastOcclusionRenderFrame == globals::state->frameCount && lastProbeUpdateCapture != frameCount) {
		CS_GPU_PASS_SELECT(interior, "Skylighting::InteriorProbeUpdate", "Skylighting::ProbeUpdate");

		auto renderer = globals::game::renderer;

		std::array<ID3D11ShaderResourceView*, 5> srvs = {
			texOcclusion->srv.get(),
			nullptr,
			shadowDataAvailable ? globals::deferred->directionalShadowLights->srv.get() : nullptr,
			shadowDataAvailable ? Util::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM].depthSRV) : nullptr,
			texZenithOcclusion->srv.get()
		};
		std::array<ID3D11UnorderedAccessView*, 5> uavs = {
			texProbeArray->uav.get(),
			texAccumFramesArray->uav.get(),
			interior ? nullptr : texShadowBitmask->uav.get(),
			interior ? nullptr : texShadowVisibility->uav.get(),
			texProbeCoverage->uav.get()
		};
		std::array<ID3D11SamplerState*, 1> samplers = {
			comparisonSampler.get()
		};

		// Update probe array
		{
			ID3D11ShaderResourceView* nullProbe = nullptr;
			context->PSSetShaderResources(50, 1, &nullProbe);
			context->PSSetShaderResources(53, 1, &nullProbe);
			ID3D11ShaderResourceView* nullViews[4] = {};
			context->VSSetShaderResources(50, (uint)std::size(nullViews), nullViews);
			context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->CSSetShader(updateShader, nullptr, 0);
			context->Dispatch((probeArrayDims[0] + 7u) >> 3, (probeArrayDims[1] + 7u) >> 3, dispatchSliceCount);
			lastProbeUpdateCapture = frameCount;
			lastProbeUpdateFrame = globals::state->frameCount;
			if (!zenithFrame && (forcedFullUpdateFrames > 0 || settings.EnableIncrementalProbeUpdates)) {
				sliceCaptureMask |= 1u << occlusionCaptureCorner;
				if (sliceCaptureMask == 0xFu) {
					if (forcedFullUpdateFrames > 0)
						forcedFullUpdateFrames -= std::min(forcedFullUpdateFrames, 4u);
					else
						sliceCursor = (dispatchSliceStart + dispatchSliceCount) % probeArrayDims[2];
					sliceCaptureMask = 0;
				}
			}
			if (!zenithFrame)
				nextOcclusionCorner = (occlusionCaptureCorner + 1u) % 4;
			previousProbeCell = pendingProbeCell;
			if (!probeDataReady) {
				probeDataReady = true;
				globals::state->UpdateFeatureData(true);
			}
		}

		// Reset
		{
			srvs.fill(nullptr);
			uavs.fill(nullptr);
			samplers.fill(nullptr);

			context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->CSSetShader(nullptr, nullptr, 0);
		}
	}

	// Set PS shader resources
	BindProbeResources(context);
}

void Skylighting::PostPostLoad()
{
	logger::debug("[SKYLIGHTING] Hooking BSLightingShaderProperty::GetPrecipitationOcclusionMapRenderPassesImp");
	stl::write_vfunc<0x2D, BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_vfunc<0x6, BSUtilityShader_SetupGeometry>(RE::VTABLE_BSUtilityShader[0]);
	stl::write_vfunc<0x7, BSUtilityShader_RestoreGeometry>(RE::VTABLE_BSUtilityShader[0]);
	stl::write_thunk_call<Main_Precipitation_RenderOcclusion>(REL::RelocationID(35560, 36559).address() + REL::Relocate<std::uintptr_t>(0x3A1, REL::Module::IsAtLeast(REL::Version(1, 7, 99, 0)) ? 0x3BF : 0x3A1, 0x2FA));

	if (globals::game::isVR)
		stl::write_thunk_call<SetViewFrustumVR>(REL::RelocationID(25643, 26185).address() + REL::Relocate(0x5D9, 0x59D, 0x5DC));
	else
		stl::write_thunk_call<SetViewFrustum>(REL::RelocationID(25643, 26185).address() + REL::Relocate(0x5D9, 0x59D, 0x5DC));
}

void Skylighting::GameLoaded()
{
	ResetSkylighting();
}

void Skylighting::OnSceneTransitionReset(bool)
{
	ResetSkylighting();
}

void Skylighting::RegisterUxActions()
{
	FEATURE_COMMAND("rebuild", "Queue a Skylighting probe rebuild on the render thread.",
		[](Feature* self, const json&) { static_cast<Skylighting*>(self)->ResetSkylighting(); });
}

//////////////////////////////////////////////////////////////

struct BSParticleShaderRainEmitter
{
	void* vftable_BSParticleShaderRainEmitter_0;
	char _pad_8[4056];
};

enum class ShaderTechnique
{
	// Sky
	SkySunOcclude = 0x2,

	// Grass
	GrassNoAlphaDirOnlyFlatLit = 0x3,
	GrassNoAlphaDirOnlyFlatLitSlope = 0x5,
	GrassNoAlphaDirOnlyVertLitSlope = 0x6,
	GrassNoAlphaDirOnlyFlatLitBillboard = 0x13,
	GrassNoAlphaDirOnlyFlatLitSlopeBillboard = 0x14,

	// Utility
	UtilityGeneralStart = 0x2B,

	// Effect
	EffectGeneralStart = 0x4000002C,

	// Lighting
	LightingGeneralStart = 0x4800002D,

	// DistantTree
	DistantTreeDistantTreeBlock = 0x5C00002E,
	DistantTreeDepth = 0x5C00002F,

	// Grass
	GrassDirOnlyFlatLit = 0x5C000030,
	GrassDirOnlyFlatLitSlope = 0x5C000032,
	GrassDirOnlyVertLitSlope = 0x5C000033,
	GrassDirOnlyFlatLitBillboard = 0x5C000040,
	GrassDirOnlyFlatLitSlopeBillboard = 0x5C000041,
	GrassRenderDepth = 0x5C00005C,

	// Sky
	SkySky = 0x5C00005E,
	SkyMoonAndStarsMask = 0x5C00005F,
	SkyStars = 0x5C000060,
	SkyTexture = 0x5C000061,
	SkyClouds = 0x5C000062,
	SkyCloudsLerp = 0x5C000063,
	SkyCloudsFade = 0x5C000064,

	// Particle
	ParticleParticles = 0x5C000065,
	ParticleParticlesGryColorAlpha = 0x5C000066,
	ParticleParticlesGryColor = 0x5C000067,
	ParticleParticlesGryAlpha = 0x5C000068,
	ParticleEnvCubeSnow = 0x5C000069,
	ParticleEnvCubeRain = 0x5C00006A,

	// Water
	WaterSimple = 0x5C00006B,
	WaterSimpleVc = 0x5C00006C,
	WaterStencil = 0x5C00006D,
	WaterStencilVc = 0x5C00006E,
	WaterDisplacementStencil = 0x5C00006F,
	WaterDisplacementStencilVc = 0x5C000070,
	WaterGeneralStart = 0x5C000071,

	// Sky
	SkySunGlare = 0x5C006072,

	// BloodSplater
	BloodSplaterFlare = 0x5C006073,
	BloodSplaterSplatter = 0x5C006074,
};

//////////////////////////////////////////////////////////////

RE::BSShaderProperty::RenderPassArray* Skylighting::BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl::thunk(
	RE::BSLightingShaderProperty* property,
	RE::BSGeometry* geometry,
	[[maybe_unused]] uint32_t renderMode,
	[[maybe_unused]] RE::BSGraphics::BSShaderAccumulator* accumulator)
{
	auto& skylighting = globals::features::skylighting;
	if (!skylighting.settings.EnableSkylighting)
		return func(property, geometry, renderMode, accumulator);

	auto batch = accumulator->GetRuntimeData().batchRenderer;
	batch->geometryGroups[14]->flags &= ~1;

	using enum RE::BSShaderProperty::EShaderPropertyFlag;
	using enum RE::BSUtilityShader::Flags;

	auto* precipitationOcclusionMapRenderPassList = &property->occlusionPasses;

	precipitationOcclusionMapRenderPassList->Clear();
	if (skylighting.inOcclusion) {
		if (property->flags.any(kSkinned) && property->flags.none(kTreeAnim))
			return precipitationOcclusionMapRenderPassList;
	} else {
		if (property->flags.any(kSkinned))
			return precipitationOcclusionMapRenderPassList;
	}

	constexpr float minOccluderRadius = 32.0f;
	const bool validOccluder = property->flags.any(kZBufferWrite) &&
	                           property->flags.none(kRefraction, kTempRefraction, kLODLandscape, kEyeReflect, kDecal, kDynamicDecal) &&
	                           (skylighting.inOcclusion || property->flags.none(kMultiTextureLandscape, kNoLODLandBlend));
	if (!validOccluder || !(geometry->worldBound.radius > minOccluderRadius))
		return precipitationOcclusionMapRenderPassList;

	if (skylighting.inOcclusion) {
		// Only occluders above a probe lie on its ray to the sky
		if (geometry->worldBound.center.z + geometry->worldBound.radius < skylighting.probeGridBottomZ - OCCLUSION_BELOW_GRID_MARGIN)
			return precipitationOcclusionMapRenderPassList;

		if (geometry->GetUserData()) {
			RE::BSFadeNode* fadeNode = nullptr;

			RE::NiNode* parent = geometry->parent;
			while (parent && !fadeNode) {
				fadeNode = parent->AsFadeNode();
				parent = parent->parent;
			}

			if (fadeNode) {
				static const RE::BSFixedString bsxKey{ "BSX" };
				if (auto extraData = fadeNode->GetExtraData(bsxKey)) {
					auto bsxFlags = (RE::BSXFlags*)extraData;
					auto value = static_cast<int32_t>(bsxFlags->value);

					if (value & Util::kDynamicGeometryBSXFlags) {
						return precipitationOcclusionMapRenderPassList;
					}
				}
			}
		}
	}

	stl::enumeration<RE::BSUtilityShader::Flags> technique;
	technique.set(RenderDepth);

	if (property->flags.any(kVertexColors)) {
		technique.set(Vc);
	}

	const auto alphaProperty = static_cast<RE::NiAlphaProperty*>(geometry->GetGeometryRuntimeData().alphaProperty.get());
	if (alphaProperty && alphaProperty->GetAlphaTesting()) {
		technique.set(Texture);
		technique.set(AlphaTest);
	}

	if (property->flags.any(kLODObjects, kHDLODObjects)) {
		technique.set(LodObject);
	}

	if (property->flags.any(kTreeAnim)) {
		technique.set(TreeAnim);
	}

	precipitationOcclusionMapRenderPassList->EmplacePass(
		globals::game::utilityShader,
		property,
		geometry,
		technique.underlying() + static_cast<uint32_t>(ShaderTechnique::UtilityGeneralStart));
	return precipitationOcclusionMapRenderPassList;
}

void Skylighting::SetViewFrustum::thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum)
{
	auto& skylighting = globals::features::skylighting;

	if (skylighting.inOcclusion && !skylighting.zenithFrame) {
		uint corner = skylighting.occlusionCaptureCorner;

		float frustumSize = a_frustum->fTop;

		a_frustum->fBottom = (corner == 0 || corner == 1) ? -frustumSize : 0.0f;
		a_frustum->fLeft = (corner == 0 || corner == 2) ? -frustumSize : 0.0f;
		a_frustum->fRight = (corner == 1 || corner == 3) ? frustumSize : 0.0f;
		a_frustum->fTop = (corner == 2 || corner == 3) ? frustumSize : 0.0f;
	}

	func(a_camera, a_frustum);
}

void Skylighting::SetViewFrustumVR::thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum, uint a_eyeIndex)
{
	auto& skylighting = globals::features::skylighting;

	if (skylighting.inOcclusion && !skylighting.zenithFrame) {
		uint corner = skylighting.occlusionCaptureCorner;

		float frustumSize = a_frustum->fTop;

		a_frustum->fBottom = (corner == 0 || corner == 1) ? -frustumSize : 0.0f;
		a_frustum->fLeft = (corner == 0 || corner == 2) ? -frustumSize : 0.0f;
		a_frustum->fRight = (corner == 1 || corner == 3) ? frustumSize : 0.0f;
		a_frustum->fTop = (corner == 2 || corner == 3) ? frustumSize : 0.0f;
	}

	func(a_camera, a_frustum, a_eyeIndex);
}

void Skylighting::RenderOcclusion()
{
	ZoneScopedS(8);
	auto shaderCache = globals::shaderCache;
	auto renderer = globals::game::renderer;
	auto sky = globals::game::sky;
	const bool interior = Util::IsInterior();

	if (!shaderCache->IsEnabled()) {
		if (!interior) {
			CS_GPU_PASS("Skylighting::PrecipitationMask");
			Main_Precipitation_RenderOcclusion::func();
		}
		return;
	}

	if (!renderer || !sky || !sky->precip)
		return;

	auto* precipitation = sky->precip;
	if (!interior) {
		CS_GPU_PASS("Skylighting::PrecipitationMask");
		auto precipitationObject = precipitation->currentPrecip ? precipitation->currentPrecip : precipitation->lastPrecip;
		if (precipitationObject) {
			auto* particleProperty = netimmerse_cast<RE::BSParticleShaderProperty*>(
				precipitationObject->GetGeometryRuntimeData().shaderProperty.get());
			if (particleProperty && particleProperty->particleEmitter) {
				precipitation->SetupMask();
				precipitation->RenderMask(static_cast<RE::BSParticleShaderRainEmitter*>(particleProperty->particleEmitter));
			}
		}
	}

	if (!settings.EnableSkylighting || !HasProbeResources())
		return;

	if (queuedResetSkylighting.exchange(false))
		ClearProbes();

	if (lastOcclusionRenderFrame == globals::state->frameCount)
		return;

	const float requestedDistance = settings.ProbeArrayWorldSizeCells * Settings::kWorldCellSize;
	if (requestedDistance != occlusionDistance) {
		occlusionDistance = requestedDistance;
		ClearProbes();
	}

	const auto eyePosition = Util::GetEyePosition(0);
	const auto cellID = GetProbeCell({ eyePosition.x, eyePosition.y, eyePosition.z });
	const bool cellMoved = cellID.x != previousProbeCell.x || cellID.y != previousProbeCell.y || cellID.z != previousProbeCell.z;
	if (settings.EnableReducedUpdateFrequency && forcedFullUpdateFrames == 0 && !cellMoved &&
		globals::state->frameCount - lastOcclusionRenderFrame < settings.OcclusionUpdateInterval)
		return;

	CS_GPU_PASS("Skylighting::SkylightingMask");
	occlusionCaptureCorner = nextOcclusionCorner;
	++frameCount;
	zenithFrame = frameCount % ZENITH_INTERVAL == 0;

	auto& precipitationTarget = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];
	const RE::BSGraphics::DepthStencilData originalTarget = precipitationTarget;
	static float& precipitationCubeSize = RE::Precipitation::GetCubeSize();
	static RE::NiPoint3& precipitationDirection = *reinterpret_cast<RE::NiPoint3*>(REL::RelocationID(515509, 401648).address());
	const float originalCubeSize = precipitationCubeSize;
	const float originalLastCubeSize = precipitation->lastCubeSize;
	const RE::NiPoint3 originalDirection = precipitationDirection;
	const bool originalOcclusionState = inOcclusion;
	bool projectionChanged = false;

	const SKSE::stl::scope_exit restoreEngineState([&]() noexcept {
		while (rasterCullOverrideDepth > 0)
			EndInteriorOcclusionGeometry();
		forceInteriorOcclusionTwoSided = false;
		inOcclusion = originalOcclusionState;
		precipitationCubeSize = originalCubeSize;
		precipitation->lastCubeSize = originalLastCubeSize;
		precipitationDirection = originalDirection;
		precipitationTarget = originalTarget;
		if (projectionChanged) {
			ZoneScopedN("Skylighting - Restore Projection");
			precipitation->UpdateProjection(precipitation->occlusionData.camera);
		}
	});

	auto* occlusionTarget = zenithFrame ? texZenithOcclusion : texOcclusion;
	if (zenithFrame) {
		// Bound to pixel shaders since the last Prepass and to grass vertex shaders since their last draw; unbind before writing it as depth
		ID3D11ShaderResourceView* nullSrv = nullptr;
		globals::d3d::context->PSSetShaderResources(52, 1, &nullSrv);
		globals::d3d::context->VSSetShaderResources(52, 1, &nullSrv);
	}
	precipitationTarget.depthSRV = Util::AsW32(occlusionTarget->srv.get());
	precipitationTarget.texture = Util::AsW32(occlusionTarget->resource.get());
	precipitationTarget.views[0] = Util::AsW32(occlusionTarget->dsv.get());
	inOcclusion = true;
	forceInteriorOcclusionTwoSided = interior;
	precipitationCubeSize = zenithFrame ? ZENITH_OCCLUSION_EXTENT : occlusionDistance;
	precipitation->lastCubeSize = precipitationCubeSize;

	float3 direction = { 0.0f, 0.0f, -1.0f };
	if (!zenithFrame) {
		constexpr float reciprocalRandMax = 1.0f / RAND_MAX;
		static int randomSeed = std::rand();
		static uint randomFrame = 0;
		float2 diskPoint = float2(randomSeed * reciprocalRandMax) +
		                   static_cast<float>(randomFrame) * float2(0.245122333753f, 0.430159709002f);
		diskPoint.x -= std::floor(diskPoint.x);
		diskPoint.y -= std::floor(diskPoint.y);
		if (++randomFrame == 1000) {
			randomFrame = 0;
			randomSeed = std::rand();
		}
		diskPoint.x = std::sqrt(diskPoint.x) * std::sin(settings.MaxZenith);
		diskPoint.y *= 2.0f * std::numbers::pi_v<float>;
		diskPoint = float2{ diskPoint.x * std::cos(diskPoint.y), diskPoint.x * std::sin(diskPoint.y) };

		direction = -float3{ diskPoint.x, diskPoint.y, std::sqrt(std::max(0.0f, 1.0f - diskPoint.LengthSquared())) };
		direction.Normalize();
	}
	precipitationDirection = { direction.x, direction.y, direction.z };

	{
		ZoneScopedN("Skylighting - Setup Projection");
		precipitation->UpdateProjection(precipitation->occlusionData.camera);
		projectionChanged = true;
		precipitation->SetupMask();
	}

	BSParticleShaderRainEmitter syntheticRain{};
	{
		CS_GPU_PASS("Skylighting::OcclusionMask");
		precipitation->RenderMask(reinterpret_cast<RE::BSParticleShaderRainEmitter*>(&syntheticRain));
	}

	const auto& projection = reinterpret_cast<RE::BSParticleShaderRainEmitter*>(&syntheticRain)->occlusionProjection;
	if (zenithFrame) {
		ZenithTransform = projection;
		zenithEyePending = true;
	} else {
		const auto basis = SphericalHarmonics::Scale(SphericalHarmonics::Evaluate(-direction), 4.0f * std::numbers::pi_v<float>);
		OcclusionSHBasis4Pi = float4{ basis.c0, basis.c1[0], basis.c1[1], basis.c1[2] };
		OcclusionTransform = projection;
	}
	lastOcclusionRenderFrame = globals::state->frameCount;
}

void Skylighting::Main_Precipitation_RenderOcclusion::thunk()
{
	globals::features::skylighting.RenderOcclusion();
}

void Skylighting::BSUtilityShader_SetupGeometry::thunk(
	RE::BSShader* a_shader,
	RE::BSRenderPass* a_pass,
	uint32_t a_renderFlags)
{
	func(a_shader, a_pass, a_renderFlags);
	globals::features::skylighting.BeginInteriorOcclusionGeometry();
}

void Skylighting::BSUtilityShader_RestoreGeometry::thunk(
	RE::BSShader* a_shader,
	RE::BSRenderPass* a_pass,
	uint32_t a_renderFlags)
{
	func(a_shader, a_pass, a_renderFlags);
	globals::features::skylighting.EndInteriorOcclusionGeometry();
}

uint32_t* Skylighting::GetRasterCullMode() const
{
	auto* shadowState = globals::game::shadowState;
	if (!shadowState)
		return nullptr;

	return globals::game::isVR ?
	           &shadowState->GetVRRuntimeData().rasterStateCullMode :
	           &shadowState->GetRuntimeData().rasterStateCullMode;
}

void Skylighting::BeginInteriorOcclusionGeometry()
{
	if (!forceInteriorOcclusionTwoSided)
		return;

	auto* rasterCullMode = GetRasterCullMode();
	if (!rasterCullMode)
		return;

	if (rasterCullOverrideDepth++ == 0)
		savedRasterCullMode = *rasterCullMode;

	constexpr uint32_t cullModeNone = 0;
	if (*rasterCullMode != cullModeNone) {
		*rasterCullMode = cullModeNone;
		globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_RASTER_CULL_MODE);
	}
}

void Skylighting::EndInteriorOcclusionGeometry()
{
	if (rasterCullOverrideDepth == 0)
		return;
	if (--rasterCullOverrideDepth != 0)
		return;

	if (auto* rasterCullMode = GetRasterCullMode(); rasterCullMode && *rasterCullMode != savedRasterCullMode) {
		*rasterCullMode = savedRasterCullMode;
		globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_RASTER_CULL_MODE);
	}
}

#undef I18N_KEY_PREFIX
