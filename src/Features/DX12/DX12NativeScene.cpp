#include "DX12NativeScene.h"
#include "../../../package/Shaders/Common/NativeLightShadowSlot.hlsli"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"

#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "../NativeLLF/NativeLightingFeature.h"
#include "DX12Control.h"
#include "DX12Resources.h"
#include "Globals.h"
#include "GpuPass.h"
#include "RE/M/MainMenu.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/U/UI.h"
#include "State.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/D3D.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"
#include "Utils/TracyZones.h"
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <ranges>
#include <tuple>
#include <unordered_map>

void DX12NativeScene::DrawSettings()
{
	const auto& control = globals::features::dx12Control;
	if (control.UsesNativeLLF()) {
		bool npc = halfRateNPC.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.half_rate_npc", "Update non-player casters every other frame"), &npc))
			halfRateNPC.store(npc, std::memory_order_relaxed);
		bool player = halfRatePlayer.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.half_rate_player", "Update player caster every other frame"), &player))
			halfRatePlayer.store(player, std::memory_order_relaxed);
		bool portalStrict = ForcePortalStrict();
		if (ImGui::Checkbox(T("menu.dx12.overdrive.force_portal_strict", "Force portal strict"), &portalStrict))
			forcePortalStrict.store(portalStrict);
		bool overdrive = RTShadowsOverdrive();
		if (ImGui::Checkbox(T("menu.dx12.overdrive.rt_shadows", "RT Shadows Overdrive"), &overdrive))
			rtShadowsOverdrive.store(overdrive, std::memory_order_relaxed);
	}
}

void DX12NativeScene::DrawDevSettings()
{
	const auto& control = globals::features::dx12Control;
	bool audit = coverageAudit.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.audit_caster_coverage", "Audit exact caster coverage"), &audit))
		coverageAudit.store(audit, std::memory_order_relaxed);
	ImGui::Text(T("menu.dx12.scene.caster_coverage_counts", "Covered: %llu | Unconfirmed: %llu"), static_cast<unsigned long long>(coveredCasterChecks.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(missingCasterChecks.load(std::memory_order_relaxed)));
	{
		int unify = int(runtimeUnificationRadius.load(std::memory_order_relaxed));
		int exclude = int(preparedExclusionRadius.load(std::memory_order_relaxed));
		if (ImGui::SliderInt(T("menu.dx12.scene.runtime_unification_radius", "Runtime light unification radius (units)"), &unify, 0, int(DX12Native::kFullShadowRadiusMax), "%d", ImGuiSliderFlags_AlwaysClamp))
			runtimeUnificationRadius.store(DX12Native::SanitizeFullShadowRadius(uint32_t(unify)), std::memory_order_relaxed);
		if (ImGui::SliderInt(T("menu.dx12.scene.prepared_exclusion_radius", "Prepared light exclusion radius (units)"), &exclude, 0, int(DX12Native::kFullShadowRadiusMax), "%d", ImGuiSliderFlags_AlwaysClamp))
			preparedExclusionRadius.store(DX12Native::SanitizeFullShadowRadius(uint32_t(exclude)), std::memory_order_relaxed);
		int interval = int(lightObservationFrames.load(std::memory_order_relaxed));
		if (ImGui::SliderInt(T("menu.dx12.scene.light_observation_interval", "Light observation interval (frames)"), &interval, 1, int(DX12Native::kMaxLightObservationFrames)))
			lightObservationFrames.store(uint32_t(interval), std::memory_order_relaxed);
		if (control.UsesNativeLLF()) {
			if (const auto frame = NativeLLF::Get().GetLatest()) {
				ImGui::Text("%s", std::format("NativeLLF: {} input | {} published | {} prepared",
									  frame->inputCount, frame->sources.size(), frame->preparedCount)
									  .c_str());
				ImGui::Text("%s", std::format("Unified: {} | Excluded: {} | Grouping publications: {}",
									  frame->unifiedCount, frame->excludedCount, frame->groupingPublications)
									  .c_str());
			}
		}
	}
	auto& enabled = debugRTLights;
	bool value = enabled.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.debug_native_lights", "Preview native lights"), &value))
		enabled.store(value, std::memory_order_relaxed);
}

bool DX12NativeScene::WantsLightPreview() const
{
	return IsNativeFrameReady() && debugRTLights.load(std::memory_order_relaxed) && globals::state && globals::state->IsDeveloperMode();
}

bool DX12NativeScene::IsOverlayVisible() const
{
	return WantsLightPreview();
}

void DX12NativeScene::DrawOverlay()
{
	if (!IsOverlayVisible() || globals::state->isMapMenuOpen)
		return;
	const auto mask = shadows.Get(globals::game::graphicsState->GetFrameCount());
	if (!mask || mask->debugLights.empty())
		return;
	const auto* viewport = ImGui::GetMainViewport();
	auto* draw = ImGui::GetForegroundDrawList();
	constexpr float markerRadius = 4.0f;
	constexpr float labelOffset = 6.0f;
	const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
	const ImU32 background = ImGui::GetColorU32(ImGuiCol_PopupBg);
	for (size_t i = 0; i < mask->debugLights.size(); ++i) {
		const auto& light = mask->debugLights[i];
		float2 uv;
		if (!Util::GetWorldFocusCoord(RE::NiPoint3{ light.position.x, light.position.y, light.position.z }, uv))
			continue;
		const ImVec2 point{ viewport->Pos.x + uv.x * viewport->Size.x, viewport->Pos.y + uv.y * viewport->Size.y };
		const char* source = i < mask->debugPreparedCount ? "P" : "R";
		const auto label = light.unifiedCount > 1 ?
		                       std::format("DXR U x{} {:08X} #{}", light.unifiedCount, light.referenceID, i) :
		                       std::format("DXR {} {:08X} #{}", source, light.referenceID, i);
		const ImVec2 text{ point.x + labelOffset, point.y - ImGui::GetTextLineHeight() * 0.5f };
		const auto size = ImGui::CalcTextSize(label.c_str());
		draw->AddCircleFilled(point, markerRadius, color);
		draw->AddRectFilled(text, ImVec2(text.x + size.x, text.y + size.y), background);
		draw->AddText(text, color, label.c_str());
	}
}

void DX12NativeScene::LoadSettings(json& input)
{
	const auto overdrive = input.value("NativeLLF", json::object());
	forcePortalStrict.store(overdrive.value("ForcePortalStrict", false));
	rtShadowsOverdrive.store(overdrive.value("RTShadowsOverdrive", false));
	const auto profile = input.value("FullRT", json::object());
	halfRateNPC.store(profile.value("HalfRateNPC", false), std::memory_order_relaxed);
	halfRatePlayer.store(profile.value("HalfRatePlayer", false), std::memory_order_relaxed);
	debugRTLights.store(profile.value("DebugNativeLights", false), std::memory_order_relaxed);
	uint32_t unify = profile.value("RuntimeUnificationRadius", DX12Native::kDefaultRuntimeUnificationRadius);
	uint32_t exclude = profile.value("PreparedExclusionRadius", DX12Native::kDefaultPreparedExclusionRadius);
	if (!profile.contains("AdditivePreparedEmission") && !profile.contains("PeakPreparedEmission")) {
		if (unify == DX12Native::kLegacyRuntimeUnificationRadius)
			unify = DX12Native::kDefaultRuntimeUnificationRadius;
		if (exclude == DX12Native::kLegacyPreparedExclusionRadius)
			exclude = DX12Native::kDefaultPreparedExclusionRadius;
	}
	runtimeUnificationRadius.store(DX12Native::SanitizeFullShadowRadius(unify), std::memory_order_relaxed);
	preparedExclusionRadius.store(DX12Native::SanitizeFullShadowRadius(exclude), std::memory_order_relaxed);
	lightObservationFrames.store(std::clamp(profile.value("LightObservationFrames", DX12Native::kDefaultLightObservationFrames), 1u, DX12Native::kMaxLightObservationFrames), std::memory_order_relaxed);
}

void DX12NativeScene::SaveSettings(json& output)
{
	output = { { "FullRT", { { "DebugNativeLights", debugRTLights.load(std::memory_order_relaxed) },
							   { "RuntimeUnificationRadius", runtimeUnificationRadius.load(std::memory_order_relaxed) },
							   { "PreparedExclusionRadius", preparedExclusionRadius.load(std::memory_order_relaxed) },
							   { "PeakPreparedEmission", true },
							   { "HalfRateNPC", halfRateNPC.load(std::memory_order_relaxed) },
							   { "HalfRatePlayer", halfRatePlayer.load(std::memory_order_relaxed) },
							   { "LightObservationFrames", lightObservationFrames.load(std::memory_order_relaxed) } } },
		{ "NativeLLF", { { "ForcePortalStrict", ForcePortalStrict() }, { "RTShadowsOverdrive", RTShadowsOverdrive() } } } };
}

void DX12NativeScene::RestoreDefaultSettings()
{
	forcePortalStrict.store(false);
	rtShadowsOverdrive.store(false);
	halfRateNPC.store(false, std::memory_order_relaxed);
	halfRatePlayer.store(false, std::memory_order_relaxed);
	debugRTLights.store(false, std::memory_order_relaxed);
	runtimeUnificationRadius.store(DX12Native::kDefaultRuntimeUnificationRadius, std::memory_order_relaxed);
	preparedExclusionRadius.store(DX12Native::kDefaultPreparedExclusionRadius, std::memory_order_relaxed);
	lightObservationFrames.store(DX12Native::kDefaultLightObservationFrames, std::memory_order_relaxed);
}

bool DX12NativeScene::AllowsNativeSceneWork() const
{
	return globals::features::dx12Control.UsesNativeLLF();
}

bool DX12NativeScene::CanOffloadShadowsInCurrentCell() const
{
	if (globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))
		return false;
	const auto* cell = Util::GetPlayerCell();
	return cell && AllowsNativeSceneWork();
}

bool DX12NativeScene::IsNativeFrameReady() const
{
	return loaded && !globals::game::isVR && globals::features::dx12Control.IsActive() &&
	       !globals::features::dx12Resources.IsLoading() && globals::game::graphicsState &&
	       nativeReadyFrame.load(std::memory_order_acquire) == globals::game::graphicsState->GetFrameCount();
}

bool DX12NativeScene::WantsRenderPassHook() const
{
	return globals::features::dx12Control.IsActive() && !globals::game::isVR;
}

bool DX12NativeScene::WantsPreShadowMapsHook() const { return WantsRenderPassHook(); }
bool DX12NativeScene::WantsOpaqueRasterReadyHook() const { return WantsRenderPassHook(); }
bool DX12NativeScene::WantsDepthPrepassReadyHook() const { return WantsRenderPassHook(); }

void DX12NativeScene::OnDepthPrepassReady()
{
	if (!globals::features::dx12Control.UsesNativeLLF() ||
		!IsNativeFrameReady())
		return;
	CS_GPU_PASS("DX12NativeScene::DepthPrepassReady");
	// Recheck camera/resolution at the later hook without depending on raster depth.
	DispatchNativeVisibility();
}

void DX12NativeScene::PrepareLoadingScene(std::shared_ptr<const DX12::Grid> grid)
{
	ApplyPendingLoadingReset();
	if (!grid || !globals::features::dx12Resources.IsLoading() || !globals::features::dx12Control.IsActive() || !AllowsNativeSceneWork() ||
		!globals::d3d::device || !globals::d3d::context ||
		!std::ranges::any_of(grid->resident, [](const auto& tile) { return tile && !tile->shapes.empty(); }))
		return;
	nativeSessionStarted = true;
	if (acceleration.Start(globals::d3d::device, globals::d3d::context))
		acceleration.RequestStaged(std::move(grid));
}

bool DX12NativeScene::EnsureShadowBackend()
{
	if (shadowBackend)
		return true;
	if (!backend) {
		std::string reason;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
		if (!backend)
			return false;
	}
	// Keep the character builder on its direct queue. Surface visibility has an independent compute queue with an explicit character fence dependency.
	auto native = *backend;
	D3D12_COMMAND_QUEUE_DESC desc{};
	desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
	D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY priority{ desc.Type, D3D12_COMMAND_QUEUE_PRIORITY_HIGH, FALSE };
	if (SUCCEEDED(native.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &priority, sizeof(priority))) &&
		priority.PriorityForTypeIsSupported)
		desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
	winrt::com_ptr<ID3D12CommandQueue> queue;
	HRESULT hr = native.d3d12Device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.put()));
	if (FAILED(hr) && desc.Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) {
		desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
		hr = native.d3d12Device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.put()));
	}
	if (SUCCEEDED(hr)) {
		queue->SetName(L"NativeLLF::SurfaceShadowQueue");
		native.commandQueue = std::move(queue);
	} else {
		// Scheduling compatibility only: execute the identical RAW kernel.
		logger::warn("[DX12NativeScene] Dedicated compute queue unavailable; using direct queue for native visibility");
	}
	shadowBackend = std::move(native);
	return true;
}

void DX12NativeScene::PreShadowMaps()
{
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.IsActive()) {
		OnRuntimeDisabled();
		return;
	}
	ApplyPendingLoadingReset();
	if (globals::features::dx12Resources.IsLoading() || !globals::state || !globals::game::graphicsState ||
		!globals::state->startupMenuInitializationComplete.load(std::memory_order_acquire) ||
		(globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))) {
		nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
		return;
	}
	if (!CanOffloadShadowsInCurrentCell()) {
		if (nativeSessionStarted)
			OnRuntimeDisabled();
		return;
	}
	nativeSessionStarted = true;
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	nativeReadyFrame.store(frame, std::memory_order_release);
	auto grid = globals::features::dx12Resources.GetGrid();
	if (!grid || grid->requested.empty() || !grid->requested.front().scope) {
		shadowLightScope.store(0, std::memory_order_release);
		return;
	}
	const uint32_t scope = grid->requested.front().scope;
	shadowLightScope.store(scope, std::memory_order_release);
	// Only a revision-coalesced mailbox handoff on this thread. All BLAS/TLAS allocations and command recording run as bounded native-pool tasks.
	if (acceleration.Start(globals::d3d::device, globals::d3d::context))
		acceleration.Request(std::move(grid));
	if (globals::features::dx12Control.UsesNativeLLF() && EnsureShadowBackend()) {
		const auto viewport = Util::ConvertToDynamic(globals::state->screenSize);
		const auto inventory = NativeLLF::Get().GetLatest();
		shadows.Prepare(*shadowBackend, std::isfinite(viewport.x) && viewport.x > 0.0f ? uint32_t(viewport.x) : 0u,
			std::isfinite(viewport.y) && viewport.y > 0.0f ? uint32_t(viewport.y) : 0u,
			inventory && inventory->scope == scope ? inventory : nullptr, frame);
		// Character acceleration does not require the camera or the light inventory. Submit it at the producer hook, before the surface dispatch is admitted.
		if (!characterCasters)
			characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>();
		characterCasters->PrepareActors(*backend, frame, scope,
			halfRateNPC.load(std::memory_order_relaxed) ? 2u : 1u,
			halfRatePlayer.load(std::memory_order_relaxed) ? 2u : 1u);
	}
}

void DX12NativeScene::OnOpaqueRasterReady()
{
	DispatchNativeVisibility();
	// Late fallback for consumers after opaque rendering.
	if (globals::game::graphicsState && globals::features::dx12Control.UsesNativeLLF()) {
		const auto frame = globals::game::graphicsState->GetFrameCount();
		BindNativeVisibility(frame);
		if (shadowBackend && IsNativeFrameReady()) {
			const auto viewport = Util::ConvertToDynamic(globals::state->screenSize);
			const auto inventory = NativeLLF::Get().GetLatest();
			shadows.Prepare(*shadowBackend, std::isfinite(viewport.x) && viewport.x > 0.0f ? uint32_t(viewport.x) : 0u,
				std::isfinite(viewport.y) && viewport.y > 0.0f ? uint32_t(viewport.y) : 0u,
				inventory && inventory->scope == shadowLightScope.load(std::memory_order_acquire) ? inventory : nullptr, frame + 1u);
		}
	}
}

void DX12NativeScene::DispatchNativeVisibility()
{
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.UsesNativeLLF())
		return;
	if (!globals::game::graphicsState || !globals::state || globals::state->isMapMenuOpen ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return;
	if (!globals::features::nativeLLF.loaded || !IsNativeFrameReady())
		return;

	ZoneScopedN("DX12NativeScene::DispatchPrimaryVisibility");
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	if (boundCurrent && boundCurrent->frame != frame)
		RetireNativeVisibility();
	shadows.BeginFrame(frame);
	const auto viewport = Util::ConvertToDynamic(globals::state->screenSize);
	const uint32_t viewportWidth = std::isfinite(viewport.x) && viewport.x > 0.0f ? uint32_t(viewport.x) : 0u;
	const uint32_t viewportHeight = std::isfinite(viewport.y) && viewport.y > 0.0f ? uint32_t(viewport.y) : 0u;
	const auto camera = Util::GetWorldCameraFrameBuffer();
	if (camera && shadows.Matches(frame, *camera, viewportWidth, viewportHeight)) {
		if (shadows.Get(frame))
			PrepareFogVisibility();
		return;
	}
	// If the early camera was replaced (e.g. jitter changed), do not expose its result.
	if (shadows.Get(frame))
		TracyPlot("NativeLLF.visibilityCameraMismatch", int64_t(1));
	if (boundCurrent)
		RetireNativeVisibility();
	shadows.Discard(frame);
	if (!viewportWidth || !viewportHeight)
		return shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::ViewportMismatch);
	if (!camera)
		return shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoCamera);
	shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::None);

	const auto nativeFrame = NativeLLF::Get().AcquireFrame(frame);
	const auto built = acceleration.GetScene();
	if (!nativeFrame || !built || !built->acceleration ||
		built->scope != shadowLightScope.load(std::memory_order_acquire) || nativeFrame->scope != built->scope)
		return shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoScene);
	if (nativeFrame->sources.empty())
		return shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoLights);

	if (!EnsureShadowBackend())
		return;

	if (!characterCasters)
		characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>();
	characterCasters->Publish(*backend, frame, built->scope,
		halfRateNPC.load(std::memory_order_relaxed) ? 2u : 1u,
		halfRatePlayer.load(std::memory_order_relaxed) ? 2u : 1u);
	auto characters = characterCasters->Get(frame, built->scope);
	const float nativeShadowReach = nativeFrame->rtShadowsOverdrive ? DX12Native::kNativeSurfaceShadowReach : 1.0f;
	const DX12Native::ShadowTraceControls controls{
		.viewportWidth = viewportWidth,
		.viewportHeight = viewportHeight,
		.captureDebugLights = WantsLightPreview(),
		.debugPreparedCount = nativeFrame->preparedShadowCount,
		.reach = nativeShadowReach,
		.overdrive = true,
		.characters = std::move(characters)
	};
	shadows.Dispatch(*shadowBackend, *camera, built, nativeFrame, frame, controls);
	tracedInventoryRevision = shadows.Matches(frame, *camera, viewportWidth, viewportHeight) ? nativeFrame->revision : 0;
	// Never offer background fog before the surface command has been submitted.
	if (shadows.Get(frame))
		PrepareFogVisibility();
}

std::function<void()> DX12NativeScene::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	// Observe visible static geometry already drawn by the existing opaque render path. This does not change render-pass state or DX11 draw behavior.
	if (!loaded || !globals::features::dx12Control.IsActive() || globals::game::isVR ||
		!pass || !pass->geometry ||
		!IsNativeFrameReady() ||
		!globals::state || globals::state->isMapMenuOpen ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return nullptr;
	ObserveRigidCaster(*pass->geometry);
	AuditCasterCoverage(*pass->geometry);
	return nullptr;
}

void DX12NativeScene::ObserveRigidCaster(RE::BSGeometry& geometry)
{
	// Opaque render passes feed this bounded CPU-only capture path. No scene traversal, readback or GPU wait.
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.IsActive() ||
		!IsNativeFrameReady())
		return;
	auto* tri = geometry.AsTriShape();
	if (!tri || geometry.AsDynamicTriShape())
		return;
	const auto& runtime = geometry.GetGeometryRuntimeData();
	if (runtime.skinInstance || runtime.alphaProperty || !runtime.rendererData ||
		!runtime.rendererData->rawVertexData || !runtime.rendererData->rawIndexData)
		return;
	// Ignore effects, sky, water and other non-lighting draws; geometry only.
	const auto* property = runtime.shaderProperty.get();
	if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
		return;
	// A drawn BSTriShape often has no user data of its own; Skyrim keeps the placed reference on an ancestor NiNode. Walk only the existing parent chain.
	bool ancestryRead = false;
	const RE::TESForm* reference = Util::FindSceneOwner(&geometry, false, &ancestryRead);
	if (!ancestryRead)
		return;
	if (reference && (reference->IsDynamicForm() || reference->IsActor())) {
		// Actor-owned rigid attachments are already captured with the skinned pose.
		if (!reference->IsActor() && globals::features::dx12Control.UsesNativeLLF() && globals::game::graphicsState) {
			const uint32_t scope = shadowLightScope.load(std::memory_order_acquire);
			if (scope) {
				if (!characterCasters)
					characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>();
				characterCasters->ObserveRigidMover(geometry, globals::game::graphicsState->GetFrameCount(), scope);
			}
		}
		return;
	}
	const auto* file = reference ? reference->GetFile(0) : nullptr;
	auto desc = runtime.vertexDesc;
	if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX))
		return;
	const auto counts = tri->GetTrishapeRuntimeData();
	const uint32_t stride = desc.GetSize();
	if (stride < 16 || stride > 256 || !counts.vertexCount || !counts.triangleCount ||
		counts.vertexCount > 65535 || counts.triangleCount > 65535)
		return;

	DX12Native::RuntimeGeometryCandidate candidate;
	candidate.referenceKey = reference && file && !file->GetFilename().empty() ?
	                             std::format("{:06X}:{}", reference->GetLocalFormID(), file->GetFilename()) :
	                             std::format("render:{:016X}", reinterpret_cast<std::uintptr_t>(&geometry));
	candidate.shapeName = geometry.name.empty() ? "<unnamed>" : geometry.name.c_str();
	candidate.requiresStability = true;
	candidate.objectIdentity = reinterpret_cast<std::uintptr_t>(&geometry);
	candidate.stride = stride;
	candidate.vertexCount = counts.vertexCount;
	candidate.triangleCount = counts.triangleCount;
	candidate.vertices = runtime.rendererData->rawVertexData;
	candidate.indices = runtime.rendererData->rawIndexData;
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			candidate.transform[4 * row + col] = geometry.world.rotate.entry[row][col] * geometry.world.scale;
	candidate.transform[3] = geometry.world.translate.x;
	candidate.transform[7] = geometry.world.translate.y;
	candidate.transform[11] = geometry.world.translate.z;
	candidate.centerX = geometry.worldBound.center.x;
	candidate.centerY = geometry.worldBound.center.y;
	const uint32_t frame = globals::game::graphicsState ?
	                           globals::game::graphicsState->GetFrameCount() :
	                           0;
	geometryCapture.Observe(candidate, frame, globals::features::dx12Resources.GetGrid());
}

void DX12NativeScene::OnLoadingMenuEvent(bool opening)
{
	if (opening)
		loadingResetPending.store(true, std::memory_order_release);
}

void DX12NativeScene::OnSceneTransitionReset(bool a_opening)
{
	if (a_opening)
		ApplyPendingLoadingReset();
}

void DX12NativeScene::ApplyPendingLoadingReset()
{
	if (!loadingResetPending.exchange(false, std::memory_order_acq_rel))
		return;
	for (auto& stream : fogVisibility)
		stream.Reset();
	fogGrids = {};
	NativeLLF::GetRenderer().ResetClusterPublication();
	RetireNativeVisibility();
	if (characterCasters)
		characterCasters->Reset();
	nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
	if (nativeSessionStarted) {
		shadowLightScope.store(0, std::memory_order_release);
		shadows.Reset();
		acceleration.Reset();
		geometryCapture.Reset();
	}
}

void DX12NativeScene::OnRuntimeDisabled()
{
	for (auto& stream : fogVisibility)
		stream.Reset();
	fogGrids = {};
	NativeLLF::GetRenderer().ResetClusterPublication();
	RetireNativeVisibility();
	characterCasters.reset();
	loadingResetPending.store(false, std::memory_order_release);
	nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
	if (!nativeSessionStarted)
		return;
	nativeSessionStarted = false;
	shadowLightScope.store(0, std::memory_order_release);
	shadows.Reset();
	acceleration.Stop();
	geometryCapture.Reset();
}

bool DX12NativeScene::CasterInTlas(RE::BSGeometry& geometry) const
{
	const auto scene = acceleration.GetScene();
	if (!scene || !scene->inputs || scene->scope != shadowLightScope.load(std::memory_order_acquire))
		return false;
	const auto* tri = geometry.AsTriShape();
	const auto& rt = geometry.GetGeometryRuntimeData();
	if (!tri || !rt.rendererData || rt.skinInstance || rt.alphaProperty || geometry.AsDynamicTriShape())
		return false;
	const auto counts = tri->GetTrishapeRuntimeData();
	auto desc = rt.vertexDesc;
	const DX12::CasterSource live{ reinterpret_cast<uintptr_t>(&geometry),
		reinterpret_cast<uintptr_t>(rt.rendererData->rawVertexData), reinterpret_cast<uintptr_t>(rt.rendererData->rawIndexData),
		counts.vertexCount, uint32_t(counts.triangleCount) * 3u, desc.GetSize(), 0 };
	std::array<float, 12> transform{};
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			transform[4 * row + col] = geometry.world.rotate.entry[row][col] * geometry.world.scale;
	transform[3] = geometry.world.translate.x;
	transform[7] = geometry.world.translate.y;
	transform[11] = geometry.world.translate.z;
	const auto [first, last] = scene->inputs->casterSources.equal_range(live.geometry);
	for (auto it = first; it != last; ++it) {
		const auto& shape = scene->inputs->geometry[it->second];
		if (DX12::SameCasterSource(shape->casterSource, live, shape->transform, transform))
			return true;
	}
	return false;
}

void DX12NativeScene::AuditCasterCoverage(RE::BSGeometry& geometry) const
{
	if (!coverageAudit.load(std::memory_order_relaxed) || !globals::state || !globals::state->IsDeveloperMode())
		return;
	(CasterInTlas(geometry) ? coveredCasterChecks : missingCasterChecks).fetch_add(1, std::memory_order_relaxed);
}

json DX12NativeScene::GetStatus() const
{
	json status = { { "active", globals::features::dx12Control.IsActive() },
		{ "clusters", NativeLLF::GetRenderer().GetClusterStatus() },
		{ "heightFog", fogVisibility[0].GetStatus() },
		{ "viewAtmosphereFog", fogVisibility[1].GetStatus() },
		{ "nativeFrameReady", IsNativeFrameReady() },
		{ "perLightVisibility", globals::features::dx12Control.UsesNativeLLF() } };
	if (const auto scheduler = DX12::PeekTaskScheduler()) {
		const auto pool = scheduler->Snapshot();
		json lanes = json::object();
		for (size_t i = 0; i < DX12::kTaskLaneCount; ++i) {
			const auto& stats = pool.lanes[i];
			lanes[DX12::kTaskLaneNames[i]] = { { "pending", stats.pending }, { "active", stats.active },
				{ "submitted", stats.submitted }, { "completed", stats.completed }, { "rejected", stats.rejected },
				{ "failed", stats.failed }, { "lastQueueUs", stats.lastQueueUs }, { "lastExecutionUs", stats.lastExecutionUs },
				{ "totalExecutionUs", stats.totalExecutionUs }, { "publications", stats.publications },
				{ "canceled", stats.canceled }, { "publicationAgeUs", stats.publicationAgeUs } };
		}
		status["taskPool"] = { { "capacity", pool.capacity }, { "active", pool.active },
			{ "peakActive", pool.peakActive }, { "accepting", pool.accepting }, { "loading", pool.loading },
			{ "shaderCompiling", pool.shaderCompiling }, { "engineCpuFraction", pool.engineCpuFraction },
			{ "captureEmaUs", pool.captureEmaUs }, { "lanes", std::move(lanes) } };
	}
	if (const auto grid = globals::features::dx12Resources.GetGrid()) {
		json active = json::array();
		json predictive = json::object();
		for (const auto& tile : grid->resident) {
			if (!tile) {
				active.push_back(nullptr);
				continue;
			}
			json rejections = json::array();
			for (const auto& [reason, count] : tile->rejectionReasons)
				rejections.push_back({ { "reason", reason }, { "count", count } });
			active.push_back({ { "x", tile->key.x }, { "y", tile->key.y }, { "state", magic_enum::enum_name(tile->state) },
				{ "shapes", tile->shapes.size() }, { "lights", tile->lights.size() }, { "bytes", tile->bytes },
				{ "failure", tile->failureReason }, { "rejections", std::move(rejections) } });
		}
		for (const auto& tile : grid->predictiveResident) {
			const auto state = tile ? std::string(magic_enum::enum_name(tile->state)) : "Missing";
			predictive[state] = predictive.value(state, 0) + 1;
		}
		status["grid"] = { { "scope", grid->requested.front().scope }, { "size", grid->size },
			{ "revision", grid->geometryRevision }, { "runtimeShapes", grid->runtimeShapes.size() },
			{ "activeTiles", std::move(active) }, { "predictiveStates", std::move(predictive) } };
	}
	if (const auto scene = acceleration.GetScene(); scene && scene->acceleration && scene->inputs) {
		status["tlas"] = { { "published", true }, { "scope", scene->scope }, { "revision", scene->geometryRevision },
			{ "instances", scene->inputs->geometry.size() }, { "preparedShapes", scene->inputs->preparedShapes },
			{ "observedShapes", scene->inputs->observedShapes }, { "duplicateShapes", scene->inputs->duplicateShapes },
			{ "triangles", scene->inputs->triangles } };
	} else {
		status["tlas"] = { { "published", false } };
	}
	status["casterCoverage"] = { { "coveredCasterChecks", coveredCasterChecks.load(std::memory_order_relaxed) },
		{ "missingCasterChecks", missingCasterChecks.load(std::memory_order_relaxed) } };
	status["trace"] = { { "lastOutcome", magic_enum::enum_name(shadows.LastOutcome()) }, { "lights", shadows.LastLightCount() },
		{ "producedVisibilitySlices", shadows.LastVisibilityCount() },
		{ "preset", "Raw" } };
	if (globals::game::graphicsState) {
		if (const auto mask = shadows.Get(globals::game::graphicsState->GetFrameCount())) {
			status["trace"]["secondaryWidth"] = mask->maskWidth;
			status["trace"]["secondaryHeight"] = mask->maskHeight;
		}
	}
	if (characterCasters) {
		const auto frame = globals::game::graphicsState ? globals::game::graphicsState->GetFrameCount() : UINT32_MAX;
		const auto casters = characterCasters->Get(frame, shadowLightScope.load(std::memory_order_acquire));
		status["characterCasters"] = { { "submitted", bool(casters) }, { "parts", casters ? casters->parts : 0u },
			{ "triangles", casters ? casters->triangles : 0u }, { "rigidInstances", casters ? casters->rigidInstances : 0u },
			{ "updateInterval", 1u },
			{ "rejectedParts", characterCasters->RejectedParts() }, { "failure", characterCasters->Failure() } };
	}
	if (globals::features::dx12Control.UsesNativeLLF()) {
		if (const auto inventory = NativeLLF::Get().GetLatest())
			status["nativeLLF"] = { { "frame", inventory->frame }, { "input", inventory->inputCount },
				{ "published", inventory->sources.size() }, { "prepared", inventory->preparedCount },
				{ "unified", inventory->unifiedCount }, { "excluded", inventory->excludedCount },
				{ "groupingPublications", inventory->groupingPublications }, { "revision", inventory->revision },
				{ "rasterRevision", inventory->rasterRevision }, { "reusedInputs", inventory->reusedInputs },
				{ "changedInputs", inventory->changedInputs },
				{ "shadowEligible", inventory->shadowLights.size() }, { "authoredShadow", inventory->authoredShadowCount },
				{ "inheritedShadow", inventory->inheritedShadowCount }, { "countPromotedShadow", inventory->promotedShadowCount },
				{ "overflow", inventory->overflowCount }, { "invalidShadowProjection", inventory->invalidShadowProjectionCount } };
	}
	return status;
}

void DX12NativeScene::RegisterUxActions()
{
	FEATURE_RENDER_QUERY("status", "Native shadow pipeline readiness, grid and published TLAS counts. Params: none.",
		[](const Feature* self, const json&) -> json { return static_cast<const DX12NativeScene*>(self)->GetStatus(); });
}

std::optional<DX12Native::FogInputs> DX12NativeScene::CaptureFogInputs(uint32_t frame) const
{
	if (!IsNativeFrameReady() || !globals::features::dx12Control.UsesNativeLLF())
		return std::nullopt;
	const auto inventory = NativeLLF::Get().Get(frame);
	const auto scene = acceleration.GetScene();
	if (!inventory || inventory->sources.empty() || !scene ||
		scene->scope != shadowLightScope.load(std::memory_order_acquire) || inventory->scope != scene->scope)
		return std::nullopt;
	const auto camera = Util::GetWorldCameraFrameBuffer();
	if (!camera)
		return std::nullopt;
	auto characters = characterCasters ? characterCasters->Get(frame, scene->scope) : nullptr;
	if (!characters && characterCasters)
		characters = characterCasters->Get(frame - 1u, scene->scope);
	return DX12Native::FogInputs{
		inventory, scene, std::move(characters), camera->CameraProjUnjitteredInverse,
		camera->CameraViewInverse, camera->CameraViewProjUnjittered, camera->CameraView,
		camera->CameraPosAdjust, {}, frame
	};
}

void DX12NativeScene::RequestFogVisibility(size_t stream, const DX12Native::FogInputs& inputs)
{
	if (!fogGrids[stream] || !globals::game::cameraNear || !globals::game::cameraFar)
		return;
	const auto cluster = NativeLLF::GetRenderer().GetCompletedClusterResource(*inputs.inventory);
	auto observed = inputs;
	observed.clusterOwner = cluster.owner;
	fogVisibility[stream].Request(globals::d3d::device, globals::d3d::context, *fogGrids[stream], observed,
		cluster.resource, cluster.size.data(), *globals::game::cameraNear, *globals::game::cameraFar);
}

void DX12NativeScene::PrepareFogVisibility()
{
	if (!globals::game::graphicsState || (!fogGrids[0] && !fogGrids[1]))
		return;
	if (const auto inputs = CaptureFogInputs(globals::game::graphicsState->GetFrameCount()))
		for (size_t stream = 0; stream < fogGrids.size(); ++stream)
			RequestFogVisibility(stream, *inputs);
}

ID3D11ShaderResourceView* DX12NativeScene::BeginFogVisibility(const DX12Native::FogReceiverGrid& grid)
{
	EndFogVisibility();
	const size_t stream = grid.distanceSlices ? 1u : 0u;
	// Grid descriptions are engine observations. Persistent producers receive them at their early hooks; this offer also handles first use and resize.
	fogGrids[stream] = grid;
	if (!globals::game::graphicsState)
		return nullptr;
	const auto inputs = CaptureFogInputs(globals::game::graphicsState->GetFrameCount());
	if (!inputs)
		return nullptr;
	const auto common = ClusteredLighting::GetActiveFrameData();
	if (common.ClusteredLightCount != inputs->inventory->sources.size())
		return nullptr;
	RequestFogVisibility(stream, *inputs);
	return fogVisibility[stream].Acquire(grid, *inputs);
}

void DX12NativeScene::RetireNativeVisibility()
{
	if (!boundCurrent || !backend)
		return;
	ID3D11ShaderResourceView* empty = nullptr;
	backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &empty);
	const auto value = nativeVisibilityConsumed.Next();
	const auto hr = backend->d3d11Context->Signal(nativeVisibilityConsumed.fence11.get(), value);
	auto held = std::move(boundCurrent);
	DX12Native::RetireAfterFences(std::move(held), backend->d3d12Device,
		{ DX12Native::FencePoint(nativeVisibilityConsumed.fence12.get(), SUCCEEDED(hr) ? value : UINT64_MAX) });
	tracedInventoryRevision = 0;
}

void DX12NativeScene::BindNativeVisibility(uint32_t frame)
{
	using namespace DX12Native;
	if (boundCurrent && boundCurrent->frame != frame)
		RetireNativeVisibility();
	if (!globals::features::dx12Control.UsesNativeLLF())
		return;
	// The first actual consumer is the last safe place to check camera freshness.
	DispatchNativeVisibility();
	// Wait for CPU submission only if the early recording is not ready yet. The existing DX11 queue fence remains the sole GPU synchronization.
	shadows.FinishPending(true);
	if (!backend)
		return;
	const auto traced = shadows.Get(frame);
	const auto inventory = NativeLLF::Get().Get(frame);
	if (!inventory || inventory->revision != tracedInventoryRevision || !traced ||
		!traced->lightVisibility || !traced->lightVisibilityFence || !traced->lightVisibilityValue) {
		RetireNativeVisibility();
		return;
	}
	PrepareFogVisibility();
	if (boundCurrent != traced) {
		try {
			if (!nativeVisibilityConsumed.fence11)
				nativeVisibilityConsumed.Create(backend->d3d12Device.get(), backend->d3d11Device.get(), "NativeLLF::VisibilityConsumed");
			const uint64_t completed = traced->lightVisibilityFence->GetCompletedValue();
			TracyPlot("NativeLLF.visibilityQueueWait", int64_t(completed < traced->lightVisibilityValue));
			if (completed == UINT64_MAX || (completed < traced->lightVisibilityValue &&
				FAILED(backend->d3d11Context->Wait(traced->lightVisibilityFence.get(), traced->lightVisibilityValue))))
				return;
		} catch (...) {
			return;
		}
		boundCurrent = traced;

	}
	ID3D11ShaderResourceView* visibility = boundCurrent->lightVisibility->srv;
	backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &visibility);
}

uint32_t DX12NativeScene::NativeShadowSlot(uint32_t frame, uint32_t index) const
{
	const auto inventory = NativeLLF::Get().Get(frame);
	if (!boundCurrent || boundCurrent->frame != frame || !inventory || inventory->revision != tracedInventoryRevision ||
		index >= inventory->raster.size())
		return DX12Native::kNoLightShadow;
	const uint32_t slot = inventory->raster[index].nativeShadow;
	return slot < boundCurrent->visibilityLightCount ? slot : DX12Native::kNoLightShadow;
}
