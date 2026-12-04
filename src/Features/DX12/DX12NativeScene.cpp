#include "DX12NativeScene.h"
#include "NativeShadowMaterialCapture.h"
#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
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
		bool portalStrict = ForcePortalStrict();
		if (ImGui::Checkbox(T("menu.dx12.overdrive.force_portal_strict", "Force portal strict"), &portalStrict))
			forcePortalStrict.store(portalStrict);
		int particleMode = int(ParticleLightMode());
		const char* particleModes[]{ T("menu.dx12.overdrive.particle_original", "Original"), T("menu.dx12.overdrive.particle_point", "Point"), T("menu.dx12.overdrive.particle_spot", "Spot") };
		if (ImGui::Combo(T("menu.dx12.overdrive.particle_type", "Particle light type"), &particleMode, particleModes, int(std::size(particleModes))))
			particleLightMode.store(uint32_t(particleMode));
		bool reconstruction = spatialShadowReconstruction.load();
		if (ImGui::Checkbox("Native shadow spatial reconstruction (5x5)", &reconstruction))
			spatialShadowReconstruction.store(reconstruction);
		ImGui::BeginDisabled(!reconstruction);
		bool dynamic = dynamicShadowBudget.load();
		if (ImGui::Checkbox("Dynamic shadow budget", &dynamic))
			dynamicShadowBudget.store(dynamic);
		ImGui::BeginDisabled(!dynamic);
		int minimum = int(minimumShadowDensity.load()) - 4;
		if (ImGui::Combo("Minimum shadow trace density (axis)", &minimum, "50%\0" "62.5%\0" "75%\0" "87.5%\0" "100%\0"))
			minimumShadowDensity.store(uint32_t(minimum + 4));
		float utilization = shadowBudgetUtilization.load() * 100.0f;
		if (ImGui::SliderFloat("Shadow budget utilization", &utilization, 25.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
			shadowBudgetUtilization.store(utilization * 0.01f);
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		ImGui::Text("Raw mode uses full density; adaptive density requires spatial reconstruction.");
		ImGui::Text("World: %u%% axis | GPU %.2f ms | queue %.2f ms | budget %.2f ms",
			shadows[0].LastDensity() * 100u / 8u, shadows[0].LastGpuMs(), shadows[0].LastQueueMs(), shadows[0].LastBudgetMs());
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
			for (size_t view = 0; view < shadows.size(); ++view) {
				const auto& trace = shadows[view];
				const auto* name = view == 0 ? "World" : "First person";
				const auto ms = trace.LastConsumerDependencyMs();
				if (ms >= 0.0f)
					ImGui::Text("%s DX11 dependency estimate: %.3f ms | ready at bind: %s | frame %u",
						name, ms, trace.LastConsumerReadyAtBind() ? "yes" : "no", trace.LastConsumerTimingFrame());
				else
					ImGui::Text("%s DX11 dependency estimate: unavailable", name);
				ImGui::Text("Invalid: %llu | dropped: %llu",
					static_cast<unsigned long long>(trace.InvalidConsumerTimingSamples()),
					static_cast<unsigned long long>(trace.DroppedConsumerTimingSamples()));
			}
			int stride = int(shadowTraceStride.load(std::memory_order_relaxed)) - 1;
			ImGui::BeginDisabled(!spatialShadowReconstruction.load(std::memory_order_relaxed) || dynamicShadowBudget.load(std::memory_order_relaxed));
			if (ImGui::Combo("Secondary trace density##dx12dev", &stride, "Full\0Quarter\0One-ninth\0"))
				shadowTraceStride.store(uint32_t(stride + 1), std::memory_order_relaxed);
			ImGui::EndDisabled();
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
	const auto mask = shadows[0].Get(globals::game::graphicsState->GetFrameCount());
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
	particleLightMode.store(std::min(overdrive.value("ParticleLightMode", 0u), 2u));
	const auto profile = input.value("FullRT", json::object());
	shadowTraceStride.store(std::clamp(profile.value("ShadowTraceStride", 1u), 1u, 3u), std::memory_order_relaxed);
	spatialShadowReconstruction.store(profile.value("ShadowSpatialReconstruction", false), std::memory_order_relaxed);
	dynamicShadowBudget.store(profile.value("DynamicShadowBudget", true));
	minimumShadowDensity.store(std::clamp(profile.value("MinimumShadowDensity", 4u), 4u, 8u));
	const auto utilization = profile.value("ShadowBudgetUtilization", 0.7f);
	shadowBudgetUtilization.store(std::isfinite(utilization) ? std::clamp(utilization, 0.25f, 1.0f) : 0.7f);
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
							   { "ShadowTraceStride", shadowTraceStride.load(std::memory_order_relaxed) },
							   { "ShadowSpatialReconstruction", spatialShadowReconstruction.load(std::memory_order_relaxed) },
							   { "DynamicShadowBudget", dynamicShadowBudget.load() },
							   { "MinimumShadowDensity", minimumShadowDensity.load() },
							   { "ShadowBudgetUtilization", shadowBudgetUtilization.load() },
							   { "RuntimeUnificationRadius", runtimeUnificationRadius.load(std::memory_order_relaxed) },
							   { "PreparedExclusionRadius", preparedExclusionRadius.load(std::memory_order_relaxed) },
							   { "PeakPreparedEmission", true },
							   { "LightObservationFrames", lightObservationFrames.load(std::memory_order_relaxed) } } },
		{ "NativeLLF", { { "ForcePortalStrict", ForcePortalStrict() }, { "ParticleLightMode", ParticleLightMode() } } } };
}

void DX12NativeScene::RestoreDefaultSettings()
{
	shadowTraceStride.store(1u, std::memory_order_relaxed);
	spatialShadowReconstruction.store(false, std::memory_order_relaxed);
	dynamicShadowBudget.store(true);
	minimumShadowDensity.store(4u);
	shadowBudgetUtilization.store(0.7f);
	forcePortalStrict.store(false);
	particleLightMode.store(0u);
	debugRTLights.store(false, std::memory_order_relaxed);
	runtimeUnificationRadius.store(DX12Native::kDefaultRuntimeUnificationRadius, std::memory_order_relaxed);
	preparedExclusionRadius.store(DX12Native::kDefaultPreparedExclusionRadius, std::memory_order_relaxed);
	lightObservationFrames.store(DX12Native::kDefaultLightObservationFrames, std::memory_order_relaxed);
}

bool DX12NativeScene::AllowsNativeSceneWork() const
{
	return globals::features::dx12Control.UsesNativeLLF();
}

bool DX12NativeScene::AllowsOutdoorContribution() const
{
	return globals::features::dx12Control.UsesNativeLLF();
}

bool DX12NativeScene::CanOffloadShadowsInCurrentCell() const
{
	if (globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))
		return false;
	const auto* cell = Util::GetPlayerCell();
	return cell && AllowsScenePreparation(cell->IsExteriorCell());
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
	if (latchedShadowFrame != frame) {
		ClearShadowLatch();
		latchedShadowFrame = frame;
	}
	auto grid = globals::features::dx12Resources.GetGrid();
	if (!grid || grid->requested.empty() || !grid->requested.front().scope) {
		shadowLightScope.store(0, std::memory_order_release);
		return;
	}
	shadowLightScope.store(grid->requested.front().scope, std::memory_order_release);
	// Only a revision-coalesced mailbox handoff on this thread. All BLAS/TLAS
	// allocations and command recording run as bounded native-pool tasks.
	if (acceleration.Start(globals::d3d::device, globals::d3d::context))
		acceleration.Request(std::move(grid));
	// Submit observations before the first immutable inventory acquisition.
	if (globals::features::dx12Control.UsesNativeLLF()) {
		NativeLLF::Get().ObserveFrame(frame);
		RequestNativeShadows(frame);
	}
	PrepareFogVisibility();
}

void DX12NativeScene::RequestNativeShadows(uint32_t frame, bool firstPerson)
{
	using namespace DX12Native;
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.UsesNativeLLF() ||
		!globals::game::graphicsState || !globals::state || globals::state->isMapMenuOpen || !IsNativeFrameReady())
		return;
	if (globals::state->permutationData.ExtraShaderDescriptor &
		static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections))
		return;

	const size_t view = firstPerson ? 1u : 0u;
	auto& trace = shadows[view];
	if (requestedShadowFrame[view] == frame)
		return;
	if (boundCurrent && boundCurrent->frame != frame)
		RetireNativeVisibility();

	// The world-camera cache is independent of the currently uploaded
	// projection. First-person must use its own active pass constants.
	const auto camera = firstPerson ?
		(Util::IsFirstPersonPass() ? std::optional{ globals::game::frameBufferCached.nonVR } : std::nullopt) :
		Util::GetWorldCameraFrameBuffer();
	if (!camera)
		return trace.ReportSkipped(ShadowMaskTrace::Outcome::NoCamera);
	const auto built = acceleration.GetScene();
	if (!built || !built->acceleration ||
		built->scope != shadowLightScope.load(std::memory_order_acquire))
		return trace.ReportSkipped(ShadowMaskTrace::Outcome::NoScene);
	const auto nativeFrame = NativeLLF::Get().AcquireFrame(frame);
	if (!nativeFrame || nativeFrame->scope != built->scope)
		return trace.ReportSkipped(ShadowMaskTrace::Outcome::NoScene);
	if (nativeFrame->sources.empty())
		return trace.ReportSkipped(ShadowMaskTrace::Outcome::NoLights);
	if (!backend) {
		std::string reason;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
		if (!backend)
			return;
	}

	if (!characterCasters)
		characterCasters = std::make_shared<NativeCharacterCasters>();
	auto characters = characterCasters->Prepare(*backend, frame, built->scope);

	const auto viewport = Util::ConvertToDynamic(globals::state->screenSize);
	const uint32_t width = std::isfinite(viewport.x) && viewport.x > 0.0f ? uint32_t(viewport.x) : 0u;
	const uint32_t height = std::isfinite(viewport.y) && viewport.y > 0.0f ? uint32_t(viewport.y) : 0u;
	if (!width || !height)
		return trace.ReportSkipped(ShadowMaskTrace::Outcome::NoCamera);
	const float nearDistance = globals::game::cameraNear ? std::max(*globals::game::cameraNear, 0.01f) : 0.1f;
	const float farDistance = globals::game::cameraFar ? std::max(*globals::game::cameraFar, nearDistance + 1.0f) : 100000.0f;
	ShadowTraceControls controls{
		.viewportWidth = width,
		.viewportHeight = height,
		.traceStride = shadowTraceStride.load(std::memory_order_relaxed),
		.captureDebugLights = !firstPerson && WantsLightPreview(),
		.reconstruct = spatialShadowReconstruction.load(std::memory_order_relaxed),
		.reach = kNativeSurfaceShadowReach,
		.primaryNear = firstPerson ? 0.01f : nearDistance,
		.primaryFar = farDistance,
		.camera = *camera,
		.firstPerson = firstPerson,
		.dynamicBudget = dynamicShadowBudget.load(),
		.minimumDensity = minimumShadowDensity.load(),
		.budgetUtilization = shadowBudgetUtilization.load()
	};
	if (trace.Request(*backend, built, nativeFrame, frame, std::move(controls), std::move(characters))) {
		requestedShadowFrame[view] = frame;
		submittedShadowFrames[view].fetch_add(1, std::memory_order_relaxed);
	}
}

void DX12NativeScene::OnOpaqueRasterReady()
{
	// Fog retains its independent caster and grid publication lifecycle.
	PrepareFogVisibility();
}

std::function<void()> DX12NativeScene::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	// Observe visible static geometry already drawn by the existing opaque
	// render path. This does not change render-pass state or DX11 draw behavior.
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
	// Opaque render passes feed this bounded
	// CPU-only capture path. No scene traversal, readback or GPU wait.
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.IsActive() ||
		!IsNativeFrameReady())
		return;
	auto* tri = geometry.AsTriShape();
	if (!tri || geometry.AsDynamicTriShape())
		return;
	const auto& runtime = geometry.GetGeometryRuntimeData();
	if (runtime.skinInstance || !runtime.rendererData ||
		!runtime.rendererData->rawVertexData || !runtime.rendererData->rawIndexData)
		return;
	// Ignore effects, sky, water and other non-lighting draws; geometry only.
	const auto* property = runtime.shaderProperty.get();
	if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
		return;
	// A drawn BSTriShape often has no user data of its own; Skyrim keeps the
	// placed reference on an ancestor NiNode. Walk only the existing parent chain.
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
					characterCasters = std::make_shared<DX12Native::NativeCharacterCasters>();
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

	auto material = DX12Native::ReceiverGeometry::CaptureMaterial(geometry, desc);
	if (!material)
		return;
	DX12Native::RuntimeGeometryCandidate candidate;
	candidate.material = std::move(*material);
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
	characterCasters.reset();
	nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
	if (nativeSessionStarted) {
		shadowLightScope.store(0, std::memory_order_release);
		for (auto& trace : shadows) trace.Reset();
		requestedShadowFrame.fill(UINT32_MAX);
	ClearShadowLatch();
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
	for (auto& trace : shadows) trace.Reset();
	requestedShadowFrame.fill(UINT32_MAX);
	ClearShadowLatch();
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
	if (!tri || !rt.rendererData || rt.skinInstance || (rt.alphaProperty && rt.alphaProperty->GetAlphaBlending()) || geometry.AsDynamicTriShape())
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
		{ "combinedShadowMask", globals::features::dx12Control.UsesNativeLLF() } };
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
	status["trace"] = { { "lastOutcome", magic_enum::enum_name(shadows[0].LastOutcome()) }, { "lights", shadows[0].LastLightCount() },
		{ "traceStride", shadows[0].LastTraceStride() }, { "adaptiveDensity", shadows[0].LastDensity() },
		{ "shadowGpuMs", shadows[0].LastGpuMs() }, { "shadowQueueMs", shadows[0].LastQueueMs() }, { "shadowBudgetMs", shadows[0].LastBudgetMs() }, { "firstPersonOutcome", magic_enum::enum_name(shadows[1].LastOutcome()) },
		{ "missedWorldSubmissions", missedShadowSubmissions[0].load(std::memory_order_relaxed) },
		{ "missedFirstPersonSubmissions", missedShadowSubmissions[1].load(std::memory_order_relaxed) },
		{ "submittedWorldFrames", submittedShadowFrames[0].load(std::memory_order_relaxed) },
		{ "submittedFirstPersonFrames", submittedShadowFrames[1].load(std::memory_order_relaxed) },
		{ "worldBindings", boundShadowFrames[0].load(std::memory_order_relaxed) },
		{ "firstPersonBindings", boundShadowFrames[1].load(std::memory_order_relaxed) } };
	for (size_t view = 0; view < shadows.size(); ++view) {
		const auto& trace = shadows[view];
		const auto ms = trace.LastConsumerDependencyMs();
		status["trace"][view == 0 ? "worldConsumer" : "firstPersonConsumer"] = {
			{ "valid", ms >= 0.0f }, { "dependencyEstimateMs", ms },
			{ "readyAtBind", trace.LastConsumerReadyAtBind() }, { "frame", trace.LastConsumerTimingFrame() },
			{ "invalidSamples", trace.InvalidConsumerTimingSamples() }, { "droppedSamples", trace.DroppedConsumerTimingSamples() } };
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
				{ "changedInputs", inventory->changedInputs } };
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
	// Grid descriptions are engine observations. Persistent producers receive
	// them at their early hooks; this offer also handles first use and resize.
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
	if (!backend)
		return;
	ID3D11ShaderResourceView* empty = nullptr;
	if (boundCurrent) {
		backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &empty);
		backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_RECEIVER_DEPTH_SLOT, 1, &empty);
		boundCurrent.reset();
	}
	if (!waitedShadowViews[0] && !waitedShadowViews[1])
		return;
	// One consumer completion marker covers every view used in the frame.
	const auto value = nativeVisibilityConsumed.Next();
	const auto hr = backend->d3d11Context->Signal(nativeVisibilityConsumed.fence11.get(), value);
	auto held = std::move(latchedShadows);
	DX12Native::RetireAfterFences(std::move(held), backend->d3d12Device,
		{ DX12Native::FencePoint(nativeVisibilityConsumed.fence12.get(), SUCCEEDED(hr) ? value : UINT64_MAX) });
	waitedShadowViews = {};
}

void DX12NativeScene::ClearShadowLatch()
{
	RetireNativeVisibility();
	latchedShadowFrame = UINT32_MAX;
	missedShadowFrame.fill(UINT32_MAX);
	latchedShadows = {};
	attemptedShadowConsumers = {};
}

void DX12NativeScene::BindNativeVisibility(uint32_t frame, bool firstPerson)
{
	using namespace DX12Native;
	if (!globals::features::dx12Control.UsesNativeLLF())
		return;
	if (latchedShadowFrame != frame) {
		ClearShadowLatch();
		latchedShadowFrame = frame;
	}
	const size_t view = firstPerson ? 1u : 0u;
	// A single attempt at the first consumer, if early submission could
	// not acquire the current scene/camera. Never retry recording per draw.
	if (!attemptedShadowConsumers[view]) {
		attemptedShadowConsumers[view] = true;
		RequestNativeShadows(frame, firstPerson);
	}
	if (!latchedShadows[view]) {
		const auto traced = shadows[view].Get(frame);
		const auto inventory = NativeLLF::Get().Get(frame);
		if (backend && inventory && traced && traced->inventory.get() == inventory.get() &&
			traced->scene->scope == shadowLightScope.load(std::memory_order_acquire) &&
			traced->mask && traced->distance && traced->sharedReady && traced->sharedValue)
			latchedShadows[view] = traced;
		else if (inventory && !inventory->sources.empty() && missedShadowFrame[view] != frame) {
			missedShadowFrame[view] = frame;
			missedShadowSubmissions[view].fetch_add(1, std::memory_order_relaxed);
		}
	}
	const auto& traced = latchedShadows[view];
	if (!backend || boundCurrent == traced)
		return;
	if (traced && !waitedShadowViews[view]) {
		try {
			if (!nativeVisibilityConsumed.fence11)
				nativeVisibilityConsumed.Create(backend->d3d12Device.get(), backend->d3d11Device.get(), "NativeLLF::VisibilityConsumed");
			// Both views remain retained until the frame boundary. Queue order
			// makes later rebinding of the same view safe without another wait.
			if (!shadows[view].WaitForConsumer(*traced))
				return;
			waitedShadowViews[view] = true;
			boundShadowFrames[view].fetch_add(1, std::memory_order_relaxed);
		} catch (...) {
			return;
		}
	}
	boundCurrent = traced;
	ID3D11ShaderResourceView* visibility = traced ? traced->mask->srv : nullptr;
	ID3D11ShaderResourceView* distance = traced ? traced->distance->srv : nullptr;
	backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &visibility);
	backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_RECEIVER_DEPTH_SLOT, 1, &distance);
}

uint32_t DX12NativeScene::NativeShadowSlot(uint32_t frame, uint32_t index) const
{
	const auto inventory = NativeLLF::Get().Get(frame);
	if (!inventory || index >= inventory->raster.size())
		return DX12Native::kNoLightShadow;
	return inventory->raster[index].nativeShadow;
}

uint32_t DX12NativeScene::NativeShadowSlotForSource(uint32_t frame, const RE::NiLight* source) const
{
	const auto inventory = NativeLLF::Get().Get(frame);
	if (!inventory)
		return DX12Native::kNoLightShadow;
	const auto it = inventory->sourceIndices.find(reinterpret_cast<uintptr_t>(source));
	return it == inventory->sourceIndices.end() ? DX12Native::kNoLightShadow : NativeShadowSlot(frame, it->second);
}
