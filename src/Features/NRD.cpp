#include "NRD.h"
#include "NRD/RenderContext.h"
#include "NRD/Diagnostics.h"
#include "VR/NRDStereo.h"

#include "Deferred.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Upscaling.h"
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/MathUtils.h"

#define I18N_KEY_PREFIX "feature.nrd."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NRD::Settings,
	Enabled)

////////////////////////////////////////////////////////////////////////////////////

void NRD::RestoreDefaultSettings()
{
	const bool wasEnabled = settings.Enabled;
	settings = {};
	if (wasEnabled != settings.Enabled) {
		historyGeneration.fetch_add(1, std::memory_order_release);
	}
}

void NRD::DrawSettings()
{
	ImGui::TextWrapped("%s", T(TKEY("description_text"),
								 "NRD provides shared denoising infrastructure for screen-space "
								 "radiance signals. Denoising runs only when requested by a supported rendering feature."));

	ImGui::Separator();
	if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled)) {
		historyGeneration.fetch_add(1, std::memory_order_release);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"),
							  "When disabled, NRD skips the guide preparation pass and consumer "
							  "features that depend on denoising will fall back to undenoised input."));
	}
}

void NRD::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	if (ImGui::TreeNode(T(TKEY("buffer_viewer"), "Buffer Viewer"))) {
		static float debugRescale = .3f;
		ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);

		const auto drawBuffers = [](const NRD& buffers) {
			BUFFER_VIEWER_NODE_TITLE(buffers.texNRDViewZ, "texNRDViewZ", debugRescale)
			BUFFER_VIEWER_NODE_TITLE(buffers.texNRDNormalRoughness, "texNRDNormalRoughness", debugRescale)
			BUFFER_VIEWER_NODE_TITLE(buffers.texNRDMV, "texNRDMV", debugRescale)
		};

		if (!globals::game::isVR) {
			drawBuffers(*this);
		} else {
			if (ImGui::TreeNode(T("feature.nrd.left_eye", "Left eye"))) {
				drawBuffers(*this);
				ImGui::TreePop();
			}
			if (ImGui::TreeNode(T("feature.nrd.right_eye", "Right eye"))) {
				if (const auto* right = NRDStereo::RightNRDDebug())
					drawBuffers(*right);
				else
					ImGui::TextUnformatted(T("feature.nrd.eye_buffers_unavailable", "Right-eye buffers are not allocated yet."));
				ImGui::TreePop();
			}
		}


		ImGui::TreePop();
	}
}

void NRD::LoadSettings(json& o_json)
{
	const bool wasEnabled = settings.Enabled;
	settings = o_json;
	if (wasEnabled != settings.Enabled)
		historyGeneration.fetch_add(1, std::memory_order_release);
}

void NRD::SaveSettings(json& o_json)
{
	o_json = settings;
}

void NRD::SetupResources()
{
	commonSettingsValidThisFrame = false;
	guidesReadyThisFrame = false;
	hasCommonFrameHistory = false;
	lastCommonGameFrame = 0;
	prevResourceSize[0] = prevResourceSize[1] = 0;
	prevRectSize[0] = prevRectSize[1] = 0;
	resourceExtent[0] = resourceExtent[1] = 0;
	texNRDMV = nullptr;
	texNRDViewZ = nullptr;
	texNRDNormalRoughness = nullptr;
	guideResourcesFailed = false;
	prepareNRDGuidesCompute = nullptr;

	lastGuideShaderAttemptFrame.reset();
	lastGuideFrame.reset();
	guideShaderFailed = false;
}

bool NRD::GetResourceExtent(uint32_t& a_width, uint32_t& a_height) const
{
	if (!texNRDViewZ || !resourceExtent[0] || !resourceExtent[1])
		return false;
	a_width = resourceExtent[0];
	a_height = resourceExtent[1];
	return true;
}

bool NRD::EnsureResourceExtent(bool a_fullExtent)
{
	auto mainTex = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (!mainTex.texture)
		return false;
	D3D11_TEXTURE2D_DESC mainDesc;
	Util::AsReal(mainTex.texture)->GetDesc(&mainDesc);

	NRDRendering::EyeTextureDesc(mainDesc);
	uint32_t width = mainDesc.Width;
	uint32_t height = mainDesc.Height;
	if (!NRDPolicy::ValidExtent(width, height))
		return false;
	const auto method = static_cast<uint32_t>(globals::features::upscaling.GetUpscaleMethod());
	const auto quality = globals::features::upscaling.settings.qualityMode;
	const bool policyChanged = method != lastResourceUpscaleMethod || quality != lastResourceQualityMode || a_fullExtent != lastFullExtent;
	lastResourceUpscaleMethod = method;
	lastResourceQualityMode = quality;
	lastFullExtent = a_fullExtent;
	if (policyChanged)
		hasCommonFrameHistory = false;
	if (!a_fullExtent) {
		const auto active = NRDRendering::ActiveSize();
		width = NRDPolicy::GuideExtent(width, static_cast<uint32_t>(active.x), resourceExtent[0], policyChanged);
		height = NRDPolicy::GuideExtent(height, static_cast<uint32_t>(active.y), resourceExtent[1], policyChanged);
		if (!NRDPolicy::ValidExtent(width, height))
			return false;
	}
	if (texNRDViewZ && width == resourceExtent[0] && height == resourceExtent[1]) {
		guideResourcesFailed = false;
		return true;
	}

	D3D11_TEXTURE2D_DESC texDesc{
		.Width = width,
		.Height = height,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R16G16_FLOAT,
		.SampleDesc = { 1, 0 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = texDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
	};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = texDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 }
	};

	guidesReadyThisFrame = false;
	texNRDMV.reset();
	texNRDViewZ.reset();
	texNRDNormalRoughness.reset();
	resourceExtent[0] = resourceExtent[1] = 0;
	NRDRendering::LogMemory("before guides", width, height);
	try {
		texNRDMV = eastl::make_unique<Texture2D>(texDesc, "NRD::MV");
		texNRDMV->CreateSRV(srvDesc);
		texNRDMV->CreateUAV(uavDesc);

		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R32_FLOAT;
		texNRDViewZ = eastl::make_unique<Texture2D>(texDesc, "NRD::ViewZ");
		texNRDViewZ->CreateSRV(srvDesc);
		texNRDViewZ->CreateUAV(uavDesc);

		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
		texNRDNormalRoughness = eastl::make_unique<Texture2D>(texDesc, "NRD::NormalRoughness");
		texNRDNormalRoughness->CreateSRV(srvDesc);
		texNRDNormalRoughness->CreateUAV(uavDesc);
	} catch (const std::exception& e) {
		logger::error("[NRD] Failed to create the guide textures ({})", e.what());
		texNRDMV = nullptr;
		texNRDViewZ = nullptr;
		texNRDNormalRoughness = nullptr;
		resourceExtent[0] = resourceExtent[1] = 0;
		guideResourcesFailed = true;
		lastFailedAllocationFrame = globals::state->frameCount;
		return false;
	}
	guideResourcesFailed = false;
	resourceExtent[0] = width;
	resourceExtent[1] = height;
	NRDRendering::LogMemory("after guides", width, height);
	return true;
}

void NRD::OnSceneTransitionReset(bool)
{
	if (globals::game::isVR && this != NRDStereo::RightNRD())
		NRDStereo::InvalidateStereo();
	hasCommonFrameHistory = false;
	commonSettingsValidThisFrame = false;
	guidesReadyThisFrame = false;
	lastGuideFrame.reset();
	historyGeneration.fetch_add(1, std::memory_order_release);
}

bool NRD::AreGuidesReady() const
{
	return guidesReadyThisFrame && lastGuideFrame == globals::state->frameCount && lastGuideGeneration == GetHistoryGeneration() && loaded && settings.Enabled;
}

void NRD::ClearShaderCache()
{
	OnSceneTransitionReset(false);
	prepareNRDGuidesCompute = nullptr;
	lastGuideShaderAttemptFrame.reset();
	guideShaderFailed = false;
	guideResourcesFailed = false;
}

void NRD::CompileComputeShaders()
{
	lastGuideShaderAttemptFrame = globals::state->frameCount;
	std::vector<std::pair<const char*, const char*>> defines;

	auto path = std::filesystem::path("Data\\Shaders\\NRD") / "prepareNRDGuides.cs.hlsl";
	if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), defines, "cs_5_0")))
		prepareNRDGuidesCompute.attach(rawPtr);
	guideShaderFailed = !prepareNRDGuidesCompute;
}

void NRD::PrepareGuides(bool a_requested, bool a_fullExtent) try
{
	if (globals::game::isVR && NRDStereo::CurrentService() != this) {
		guidesReadyThisFrame = false;
		return;
	}
	if (a_requested && AreGuidesReady() && a_fullExtent == lastFullExtent)
		return;
	if (lastGuideGeneration != GetHistoryGeneration())
		hasCommonFrameHistory = false;
	commonSettingsValidThisFrame = false;
	guidesReadyThisFrame = false;
	if (!a_requested || !loaded || !settings.Enabled) {
		texNRDMV.reset();
		texNRDViewZ.reset();
		texNRDNormalRoughness.reset();
		resourceExtent[0] = resourceExtent[1] = 0;
		hasCommonFrameHistory = false;
		return;
	}
	if (NRDRendering::ShouldDeferAllocation())
		return;
	if (!prepareNRDGuidesCompute && (!lastGuideShaderAttemptFrame || globals::state->frameCount - *lastGuideShaderAttemptFrame >= NRDPolicy::kRetryFrames)) {
		try {
			CompileComputeShaders();
		} catch (const std::exception& e) {
			guideShaderFailed = true;
			logger::warn("[NRD] Guide shader retry failed: {}", e.what());
		}
	}
	if (!prepareNRDGuidesCompute || (guideResourcesFailed && globals::state->frameCount - lastFailedAllocationFrame < NRDPolicy::kRetryFrames))
		return;
	if (!EnsureResourceExtent(a_fullExtent))
		return;

	if (!a_requested || !settings.Enabled || !prepareNRDGuidesCompute || !texNRDViewZ || !texNRDNormalRoughness || !texNRDMV)
		return;

	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto rts = renderer->GetRuntimeData().renderTargets;

	ZoneScoped;
	CS_GPU_PASS("NRD::PrepareGuides");

	auto normal = rts[NORMALROUGHNESS];

	float2 dynres = NRDRendering::ActiveSize();

	const SKSE::stl::scope_exit unbindEye([] { NRDRendering::UnbindEye(); });
	NRDRendering::BindEye();
	globals::state->BindSharedDataCS(context);

	std::array<ID3D11ShaderResourceView*, 2> guideSRVs = {
		NRDRendering::Crop(NRDRendering::Input::Depth, Util::GetCurrentSceneDepthSRV(false)),
		NRDRendering::Crop(NRDRendering::Input::Normal, Util::AsReal(normal.SRV))
	};
	if (!guideSRVs[0] || !guideSRVs[1] || dynres.x < 1 || dynres.y < 1 || dynres.x > resourceExtent[0] || dynres.y > resourceExtent[1])
		return;
	std::array<ID3D11UnorderedAccessView*, 2> guideUAVs = {
		texNRDViewZ->uav.get(),
		texNRDNormalRoughness->uav.get()
	};

	context->CSSetShaderResources(0, (uint)guideSRVs.size(), guideSRVs.data());
	context->CSSetUnorderedAccessViews(0, (uint)guideUAVs.size(), guideUAVs.data(), nullptr);
	context->CSSetShader(prepareNRDGuidesCompute.get(), nullptr, 0);
	context->Dispatch(NRDPolicy::DispatchGroups(static_cast<uint32_t>(dynres.x)), NRDPolicy::DispatchGroups(static_cast<uint32_t>(dynres.y)), 1);

	std::array<ID3D11ShaderResourceView*, 2> nullSRVs = { nullptr };
	std::array<ID3D11UnorderedAccessView*, 2> nullUAVs = { nullptr };
	context->CSSetShaderResources(0, (uint)nullSRVs.size(), nullSRVs.data());
	context->CSSetUnorderedAccessViews(0, (uint)nullUAVs.size(), nullUAVs.data(), nullptr);
	context->CSSetShader(nullptr, nullptr, 0);

	// Motion Vector is used as both SRV and UAV by ReBLUR; snapshot the game's
	// MV target so we can rebind it through NRD's UAV slot without aliasing.
	guidesReadyThisFrame = RefreshMotionVectors();
	if (guidesReadyThisFrame) {
		lastGuideFrame = globals::state->frameCount;
		lastGuideGeneration = GetHistoryGeneration();
	}
} catch (const std::exception& e) {
	logger::error("[NRD] Guide preparation failed: {}", e.what());
	NRDRendering::ClearComputeBindings();
	OnSceneTransitionReset(false);
	guideResourcesFailed = true;
	lastFailedAllocationFrame = globals::state->frameCount;
}

bool NRD::RefreshMotionVectors()
{
	const auto motion = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	auto* source = motion.texture ? Util::AsReal(motion.texture) : nullptr;
	if (!source || !texNRDMV)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	source->GetDesc(&desc);
	const auto active = NRDRendering::ActiveSize();
	const UINT w = static_cast<UINT>(active.x), h = static_cast<UINT>(active.y), x = NRDRendering::Eye() * w;
	if (!NRDPolicy::ValidCrop(w, h, x, desc.Width, desc.Height) || w > texNRDMV->desc.Width || h > texNRDMV->desc.Height || desc.SampleDesc.Count != 1 || (desc.Format != DXGI_FORMAT_R16G16_FLOAT && desc.Format != DXGI_FORMAT_R16G16_TYPELESS)) {
		logger::error("[NRD] Invalid motion-vector copy extent {}x{} at x={} (source {}x{}, destination {}x{})", w, h, x, desc.Width, desc.Height, texNRDMV->desc.Width, texNRDMV->desc.Height);
		return false;
	}
	const D3D11_BOX box{ x, 0, 0, x + w, h, 1 };
	globals::d3d::context->CopySubresourceRegion(texNRDMV->resource.get(), 0, 0, 0, 0, source, 0, &box);
	return true;
}

const nrd::CommonSettings& NRD::GetCommonSettings()
{
	if (!AreGuidesReady())
		throw std::logic_error("NRD: common settings requested before guide preparation");
	if (commonSettingsValidThisFrame && lastCommonGameFrame == globals::state->frameCount)
		return commonSettings;

	float2 screenSize = NRDRendering::FullSize();
	float2 dynres = NRDRendering::ActiveSize();

	auto fullW = texNRDViewZ ? texNRDViewZ->desc.Width : (uint32_t)screenSize.x;
	auto fullH = texNRDViewZ ? texNRDViewZ->desc.Height : (uint32_t)screenSize.y;

	commonSettings = nrd::CommonSettings{};
	const uint16_t resourceSize[2] = { (uint16_t)fullW, (uint16_t)fullH };
	const uint16_t rectSize[2] = { (uint16_t)dynres.x, (uint16_t)dynres.y };
	const bool resourceSizeChanged = hasCommonFrameHistory &&
	                                 (resourceSize[0] != prevResourceSize[0] || resourceSize[1] != prevResourceSize[1]);

	commonSettings.resourceSize[0] = resourceSize[0];
	commonSettings.resourceSize[1] = resourceSize[1];
	commonSettings.resourceSizePrev[0] = hasCommonFrameHistory ? prevResourceSize[0] : resourceSize[0];
	commonSettings.resourceSizePrev[1] = hasCommonFrameHistory ? prevResourceSize[1] : resourceSize[1];
	commonSettings.rectSize[0] = rectSize[0];
	commonSettings.rectSize[1] = rectSize[1];
	commonSettings.rectSizePrev[0] = hasCommonFrameHistory ? prevRectSize[0] : rectSize[0];
	commonSettings.rectSizePrev[1] = hasCommonFrameHistory ? prevRectSize[1] : rectSize[1];

	auto viewMat = globals::game::frameBufferCached.GetCameraView(NRDRendering::Eye()).Transpose();
	auto projMat = globals::game::frameBufferCached.GetCameraProjUnjittered(NRDRendering::Eye()).Transpose();

	auto adjust = globals::game::frameBufferCached.GetCameraPosAdjust(NRDRendering::Eye());
	float3 cameraWorldPos{ adjust.x, adjust.y, adjust.z };
	DirectX::XMMATRIX translationMat = DirectX::XMMatrixTranslation(-cameraWorldPos.x, -cameraWorldPos.y, -cameraWorldPos.z);
	worldToViewMat = DirectX::XMMatrixMultiply(translationMat, viewMat);

	memcpy(commonSettings.viewToClipMatrix, &projMat, sizeof(float) * 16);
	memcpy(commonSettings.viewToClipMatrixPrev, hasCommonFrameHistory ? &prevProjMatrix : &projMat, sizeof(float) * 16);
	memcpy(commonSettings.worldToViewMatrix, &worldToViewMat, sizeof(float) * 16);
	memcpy(commonSettings.worldToViewMatrixPrev, hasCommonFrameHistory ? &prevWorldToViewMat : &worldToViewMat, sizeof(float) * 16);

	commonSettings.motionVectorScale[0] = 1.0f;
	commonSettings.motionVectorScale[1] = 1.0f;
	commonSettings.motionVectorScale[2] = 0.0f;
	commonSettings.isMotionVectorInWorldSpace = false;

	auto jitter = globals::features::upscaling.jitter;
	commonSettings.cameraJitter[0] = jitter.x;
	commonSettings.cameraJitter[1] = jitter.y;
	commonSettings.cameraJitterPrev[0] = hasCommonFrameHistory ? prevJitter.x : jitter.x;
	commonSettings.cameraJitterPrev[1] = hasCommonFrameHistory ? prevJitter.y : jitter.y;

	const uint32_t gameFrame = globals::state->frameCount;
	commonSettings.frameIndex = gameFrame;
	commonSettings.denoisingRange = NRDPolicy::kDenoisingRange;

	// A changing rect is normal dynamic-resolution operation; NRD consumes both
	// rectSize and rectSizePrev and should retain history across that transition.
	if (NRDPolicy::RestartHistory(hasCommonFrameHistory, gameFrame, lastCommonGameFrame, resourceSizeChanged, globals::state->ShouldResetHistory()))
		commonSettings.accumulationMode = nrd::AccumulationMode::CLEAR_AND_RESTART;

	const auto frameTime = std::chrono::steady_clock::now();
	if (hasCommonFrameHistory && gameFrame == lastCommonGameFrame + 1) {
		const float frameSeconds = std::chrono::duration<float>(frameTime - lastCommonFrameTime).count();
		if (frameSeconds > 0.0f && frameSeconds < NRDPolicy::kMaxFrameInterval)
			smoothedFps += (1.0f / frameSeconds - smoothedFps) * NRDPolicy::kFpsSmoothing;
	}
	lastCommonFrameTime = frameTime;
	lastCommonGameFrame = gameFrame;
	hasCommonFrameHistory = true;

	prevWorldToViewMat = worldToViewMat;
	prevProjMatrix = projMat;
	prevJitter = jitter;
	prevResourceSize[0] = resourceSize[0];
	prevResourceSize[1] = resourceSize[1];
	prevRectSize[0] = rectSize[0];
	prevRectSize[1] = rectSize[1];

	commonSettingsValidThisFrame = true;
	return commonSettings;
}

void NRD::ApplyReblurSettings(nrd::ReblurSettings& out, const REBLURSettings& in, nrd::CheckerboardMode checkerboard) const
{
	const float fps = std::clamp(smoothedFps, NRDPolicy::kMinFrameRate, NRDPolicy::kMaxFrameRate);
	const auto toFrames = [fps](uint32_t a_framesAt60, uint32_t a_minimum) {
		if (a_framesAt60 == 0)
			return 0u;
		// Clamp before the SDK converts to uint32_t, not just after conversion.
		a_framesAt60 = std::min(a_framesAt60, nrd::REBLUR_MAX_HISTORY_FRAME_NUM * 2u);
		return std::max(nrd::GetMaxAccumulatedFrameNum((float)a_framesAt60 / NRDPolicy::kReferenceFrameRate, fps), a_minimum);
	};
	out.maxAccumulatedFrameNum = std::min(toFrames(in.MaxAccumulatedFrameNum, 1), nrd::REBLUR_MAX_HISTORY_FRAME_NUM);
	out.maxFastAccumulatedFrameNum = std::min(toFrames(in.MaxFastAccumulatedFrameNum, 1), out.maxAccumulatedFrameNum);
	out.maxStabilizedFrameNum = std::min(toFrames(in.MaxStabilizedFrameNum, 1), out.maxAccumulatedFrameNum);
	out.historyFixFrameNum = out.maxFastAccumulatedFrameNum > 0 ? std::min(toFrames(in.HistoryFixFrameNum, 1), out.maxFastAccumulatedFrameNum - 1) : 0;
	out.historyFixBasePixelStride = std::max(in.HistoryFixBasePixelStride, 1u);
	out.historyFixAlternatePixelStride = std::max(in.HistoryFixAlternatePixelStride, 1u);
	out.fastHistoryClampingSigmaScale = Util::ClampFinite(in.FastHistoryClampingSigmaScale, 1.0f, 3.0f, REBLURSettings{}.FastHistoryClampingSigmaScale);
	out.diffusePrepassBlurRadius = 0.0f;
	out.minHitDistanceWeight = Util::ClampFinite(in.MinHitDistanceWeight, 0.0001f, 0.2f, REBLURSettings{}.MinHitDistanceWeight);
	const auto finite = [](float a_value, float a_fallback) { return std::isfinite(a_value) ? a_value : a_fallback; };
	out.minBlurRadius = std::clamp(finite(in.MinBlurRadius, 1.0f), 0.0f, 200.0f);
	out.maxBlurRadius = std::clamp(finite(in.MaxBlurRadius, 30.0f), out.minBlurRadius, 200.0f);
	out.lobeAngleFraction = Util::ClampFinite(in.LobeAngleFraction, 0.0f, 1.0f, REBLURSettings{}.LobeAngleFraction);
	out.roughnessFraction = Util::ClampFinite(in.RoughnessFraction, 0.0f, 1.0f, REBLURSettings{}.RoughnessFraction);
	out.planeDistanceSensitivity = std::clamp(finite(in.PlaneDistanceSensitivity, 0.02f), 0.0f, 1.0f);
	out.enableAntiFirefly = true;
	out.hitDistanceReconstructionMode = static_cast<nrd::HitDistanceReconstructionMode>(std::min(in.HitDistanceReconstructionMode, 2u));
	out.checkerboardMode = checkerboard;
	out.returnHistoryLengthInsteadOfOcclusion = in.ReturnHistoryLength;
}

bool NRD::DrawReblurSettings(REBLURSettings& s, bool showAdvanced, const char* tag)
{
	bool changed = false;
	ImGui::PushID(tag);

	if (showAdvanced) {
		ImGui::SeparatorText(T(TKEY("accumulation"), "Accumulation"));
		{
			int v = (int)s.MaxAccumulatedFrameNum;
			if (ImGui::SliderInt(T(TKEY("max_accumulated_frames_at_60fps"), "Max Accumulated Frames (at 60 FPS)"), &v, 1, (int)nrd::REBLUR_MAX_HISTORY_FRAME_NUM, "%d", ImGuiSliderFlags_AlwaysClamp)) {
				s.MaxAccumulatedFrameNum = (uint32_t)v;
				changed = true;
			}

			v = (int)s.MaxFastAccumulatedFrameNum;
			if (ImGui::SliderInt(T(TKEY("max_fast_accumulated_frames_at_60fps"), "Max Fast Accumulated Frames (at 60 FPS)"), &v, 1, (int)s.MaxAccumulatedFrameNum, "%d", ImGuiSliderFlags_AlwaysClamp)) {
				s.MaxFastAccumulatedFrameNum = (uint32_t)v;
				changed = true;
			}

			v = (int)s.MaxStabilizedFrameNum;
			if (ImGui::SliderInt(T(TKEY("max_stabilized_frames_at_60fps"), "Max Stabilized Frames (at 60 FPS)"), &v, 0, (int)s.MaxAccumulatedFrameNum, "%d", ImGuiSliderFlags_AlwaysClamp)) {
				s.MaxStabilizedFrameNum = (uint32_t)v;
				changed = true;
			}
		}

		ImGui::SeparatorText(T(TKEY("spatial_filter"), "Spatial Filter"));
		{
			changed |= ImGui::SliderFloat(T(TKEY("min_blur_radius"), "Min Blur Radius"), &s.MinBlurRadius, 0.0f, 10.0f, "%.1f px");
			changed |= ImGui::SliderFloat(T(TKEY("max_blur_radius"), "Max Blur Radius"), &s.MaxBlurRadius, 0.0f, 60.0f, "%.1f px");
			changed |= ImGui::SliderFloat(T(TKEY("lobe_angle_fraction"), "Lobe Angle Fraction"), &s.LobeAngleFraction, 0.0f, 1.0f, "%.2f");
			changed |= ImGui::SliderFloat(T(TKEY("roughness_fraction"), "Roughness Fraction"), &s.RoughnessFraction, 0.0f, 1.0f, "%.2f");
			changed |= ImGui::SliderFloat(T(TKEY("plane_distance_sensitivity"), "Plane Distance Sensitivity"), &s.PlaneDistanceSensitivity, 0.0f, 0.1f, "%.4f");
		}

		ImGui::SeparatorText(T(TKEY("quality"), "Quality"));
		{
			changed |= ImGui::SliderFloat(T(TKEY("fast_history_clamping_sigma"), "Fast History Clamping Sigma"), &s.FastHistoryClampingSigmaScale, 1.0f, 3.0f, "%.2f");
			changed |= ImGui::SliderFloat(T(TKEY("min_hit_distance_weight"), "Min Hit Distance Weight"), &s.MinHitDistanceWeight, 0.0001f, 0.2f, "%.4f");

			int v = (int)s.HistoryFixFrameNum;
			if (ImGui::SliderInt(T(TKEY("history_fix_frames_at_60fps"), "History Fix Frames (at 60 FPS)"), &v, 0, 4, "%d", ImGuiSliderFlags_AlwaysClamp)) {
				s.HistoryFixFrameNum = (uint32_t)v;
				changed = true;
			}

			v = (int)s.HistoryFixBasePixelStride;
			if (ImGui::SliderInt(T(TKEY("history_fix_pixel_stride"), "History Fix Pixel Stride"), &v, 1, 20, "%d", ImGuiSliderFlags_AlwaysClamp)) {
				s.HistoryFixBasePixelStride = (uint32_t)v;
				changed = true;
			}

			const char* hitDistReconModes[] = { T(TKEY("hit_distance_off"), "Off"), T(TKEY("hit_distance_area_3x3"), "3x3 Area"), T(TKEY("hit_distance_area_5x5"), "5x5 Area") };
			int hdMode = (int)s.HitDistanceReconstructionMode;
			if (ImGui::Combo(T(TKEY("hit_distance_reconstruction"), "Hit Distance Reconstruction"), &hdMode, hitDistReconModes, IM_ARRAYSIZE(hitDistReconModes))) {
				s.HitDistanceReconstructionMode = (uint32_t)hdMode;
				changed = true;
			}
		}
	}

	ImGui::PopID();
	return changed;
}

bool NRD::DrawReblurDebugSettings(REBLURSettings& s, const char* tag)
{
	bool changed = false;
	ImGui::PushID(tag);
	changed |= ImGui::SliderFloat(T(TKEY("split_screen"), "Split Screen"), &s.SplitScreen, 0.0f, 1.0f, "%.2f");
	changed |= ImGui::Checkbox(T(TKEY("nrd_validation_overlay"), "NRD Validation Overlay"), &s.EnableValidation);
	changed |= ImGui::Checkbox(T(TKEY("output_history_length"), "Output History Length"), &s.ReturnHistoryLength);
	ImGui::PopID();
	return changed;
}

#undef I18N_KEY_PREFIX
