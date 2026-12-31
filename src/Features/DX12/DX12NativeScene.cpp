#include "DX12NativeScene.h"
#include "../../../package/Shaders/Common/NativeLightShadowSlot.hlsli"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include "Features/ReverseZ.h"
#include "NativeGeometryPolicy.h"
#include "RE/T/TESWorldSpace.h"

#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "../NativeLLF/NativeLightingFeature.h"
#include "DX12Control.h"
#include "DX12ControlMode.h"
#include "DX12Resources.h"
#include "Deferred.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Menu/ThemeManager.h"
#include "RE/M/MainMenu.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/U/UI.h"
#include "ScenePrepWorker.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"
#include <Windows.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace DX12Native
{
	std::optional<CameraStateEntry> ReadCameraStateEntry(RE::BSGraphics::CameraStateData& entry, bool jittered)
	{
		if (globals::game::isVR)
			return std::nullopt;
		const auto* view = entry.GetViewData();
		const auto* runtime = entry.GetFlatRuntimeData();
		if (!view || !runtime)
			return std::nullopt;
		return CameraStateEntry{ *view, runtime->posAdjust, runtime->previousPosAdjust, jittered };
	}

	std::optional<CameraStateEntry> GetWorldCameraStateEntry()
	{
		if (globals::game::isVR)
			return std::nullopt;
		auto* entry = Util::FindWorldCameraEntry();
		if (!entry)
			return std::nullopt;
		const bool jittered = globals::game::graphicsState->FindCameraDataCache(RE::Main::WorldRootCamera(), true) == entry;
		return ReadCameraStateEntry(*entry, jittered);
	}

	globals::FrameBuffer BuildWorldCameraFrameBuffer(const CameraStateEntry& entry)
	{
		const auto& view = entry.viewData;
		const auto viewInverse = view.viewMat.Invert();
		const auto projection = viewInverse * view.viewProjMat;
		const auto projectionUnjittered = viewInverse * view.viewProjMatrixUnjittered;
		auto frameBuffer = globals::game::frameBufferCached.nonVR;
		frameBuffer.CameraView = view.viewMat.Transpose();
		frameBuffer.CameraProj = projection.Transpose();
		frameBuffer.CameraViewProj = view.viewProjMat.Transpose();
		frameBuffer.CameraViewProjUnjittered = view.viewProjMatrixUnjittered.Transpose();
		frameBuffer.CameraPreviousViewProjUnjittered = view.previousViewProjMatrixUnjittered.Transpose();
		frameBuffer.CameraProjUnjittered = projectionUnjittered.Transpose();
		frameBuffer.CameraProjUnjitteredInverse = projectionUnjittered.Invert().Transpose();
		frameBuffer.CameraViewInverse = viewInverse.Transpose();
		frameBuffer.CameraViewProjInverse = view.viewProjMat.Invert().Transpose();
		frameBuffer.CameraProjInverse = projection.Invert().Transpose();
		frameBuffer.CameraPosAdjust = float4(entry.posAdjust.x, entry.posAdjust.y, entry.posAdjust.z, frameBuffer.CameraPosAdjust.w);
		frameBuffer.CameraPreviousPosAdjust = float4(entry.previousPosAdjust.x, entry.previousPosAdjust.y, entry.previousPosAdjust.z,
			frameBuffer.CameraPreviousPosAdjust.w);
		return frameBuffer;
	}
}

namespace
{
	struct WorldCameraObservation
	{
		uint32_t frame = UINT32_MAX;
		const RE::NiCamera* camera = nullptr;
		DX12Native::CameraStateEntry entry{};
		float jitterX = 0.0f, jitterY = 0.0f;
		bool jittered = false;
	};
	thread_local WorldCameraObservation worldCameraObservation, visibilityOfferCamera;
	thread_local uint32_t visibilityOfferWidth = 0, visibilityOfferHeight = 0;
	thread_local bool cameraPublicationInProgress = false;

	bool SameView(const RE::BSGraphics::ViewData& a, const RE::BSGraphics::ViewData& b)
	{
		return std::memcmp(&a.viewMat, &b.viewMat, sizeof(a.viewMat)) == 0 &&
		       std::memcmp(&a.viewProjMat, &b.viewProjMat, sizeof(a.viewProjMat)) == 0;
	}

	bool SamePublishedView(const RE::BSGraphics::ViewData& cache, const RE::BSGraphics::ViewData& published)
	{
		if (SameView(cache, published))
			return true;
		if (std::memcmp(&cache.viewMat, &published.viewMat, sizeof(cache.viewMat)) != 0)
			return false;
		for (bool rowAxis : { false, true }) {
			auto reversed = cache.viewProjMat;
			for (uint32_t i = 0; i < 4; ++i) {
				if (rowAxis)
					reversed.m[2][i] = reversed.m[3][i] - reversed.m[2][i];
				else
					reversed.m[i][2] = reversed.m[i][3] - reversed.m[i][2];
			}
			if (std::memcmp(&reversed, &published.viewProjMat, sizeof(reversed)) == 0)
				return true;
		}
		return false;
	}

	bool SamePosition(const RE::NiPoint3& a, const RE::NiPoint3& b)
	{
		return a.x == b.x && a.y == b.y && a.z == b.z;
	}

	bool IsWorldCameraContext()
	{
		return globals::state && globals::game::graphicsState && !globals::game::isVR && !globals::state->isMapMenuOpen &&
		       !(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections));
	}

	std::pair<uint32_t, uint32_t> WorldRenderExtent()
	{
		// The upscaler keeps dynamic resolution locked until the world is drawn, but the world still uses the scaled size.
		const auto size = Util::ConvertToDynamic(globals::state->screenSize, true);
		const auto pixels = [](float value) { return std::isfinite(value) && value > 0.0f ? uint32_t(std::lround(value)) : 0u; };
		return { pixels(size.x), pixels(size.y) };
	}

	void RecordWorldCamera(const DX12Native::CameraStateEntry& entry, bool jittered)
	{
		auto* graphics = globals::game::graphicsState;
		worldCameraObservation = { graphics->GetFrameCount(), RE::Main::WorldRootCamera(), entry,
			graphics->projectionPosScaleX, graphics->projectionPosScaleY, jittered };
	}

	bool RecordPublishedWorldCamera()
	{
		if (!IsWorldCameraContext() || !globals::game::shadowState)
			return false;
		const auto entry = DX12Native::GetWorldCameraStateEntry();
		if (!entry || !SamePublishedView(entry->viewData, Util::GetCameraData(0)) || !SamePosition(entry->posAdjust, Util::GetEyePosition(0)))
			return false;
		RecordWorldCamera(*entry, entry->useJitter);
		return true;
	}

	const WorldCameraObservation* FreshWorldCameraObservation(uint32_t frame)
	{
		if (!IsWorldCameraContext())
			return nullptr;
		auto* graphics = globals::game::graphicsState;
		const auto& observed = worldCameraObservation;
		const auto entry = DX12Native::GetWorldCameraStateEntry();
		if (observed.frame != frame || observed.camera != RE::Main::WorldRootCamera() || !entry ||
			observed.jitterX != graphics->projectionPosScaleX || observed.jitterY != graphics->projectionPosScaleY ||
			(!observed.jittered && (observed.jitterX != 0.0f || observed.jitterY != 0.0f)) ||
			!SameView(observed.entry.viewData, entry->viewData) || !SamePosition(observed.entry.posAdjust, entry->posAdjust))
			return nullptr;
		return &observed;
	}

	bool SameOfferCamera(const WorldCameraObservation& a, const WorldCameraObservation& b)
	{
		return a.frame == b.frame && a.camera == b.camera && a.jitterX == b.jitterX && a.jitterY == b.jitterY &&
		       a.jittered == b.jittered && SameView(a.entry.viewData, b.entry.viewData) && SamePosition(a.entry.posAdjust, b.entry.posAdjust);
	}
}

uint32_t DX12NativeScene::NativeLLFObservationInterval() const
{
	return DX12Native::AdaptiveLightObservationInterval(DX12Native::kDefaultLightObservationFrames, DX12::WorkloadBudget().AppliedPressure());
}

void DX12NativeScene::DrawSettings()
{
	const auto& control = globals::features::dx12Control;
	if (control.UsesNativeLLF() && UsesPerLightVisibility()) {
		bool overdrive = RTShadowsOverdrive();
		if (ImGui::Checkbox(T("menu.dx12.overdrive.rt_shadows", "RT Shadows Overdrive"), &overdrive))
			rtShadowsOverdrive.store(overdrive, std::memory_order_relaxed);
		if (!control.ExecutesRaytracedIllumination()) {
			bool soft = softShadows.load(std::memory_order_relaxed);
			if (ImGui::Checkbox(T("menu.dx12.scene.soft_shadows", "Soft Shadows"), &soft))
				softShadows.store(soft, std::memory_order_relaxed);
			float softness = shadowSoftness.load(std::memory_order_relaxed);
			ImGui::BeginDisabled(!soft);
			if (ImGui::SliderFloat(T("menu.dx12.scene.shadow_softness", "Softness"), &softness, 0.0f, 1.0f, "%.2f"))
				shadowSoftness.store(softness, std::memory_order_relaxed);
			ImGui::EndDisabled();
		}
	}
}

void DX12NativeScene::DrawDevSettings()
{
	const auto& control = globals::features::dx12Control;
	if (control.UsesNativeLLF()) {
		ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
		ImGui::TextDisabled(T("menu.dx12.scene.character_update_stats", "Character updates: NPC every %u frame(s) | Player every %u frame(s)"),
			DX12::kCharacterUpdateInterval, DX12::kCharacterUpdateInterval);
	}
	bool audit = coverageAudit.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.audit_caster_coverage", "Audit exact caster coverage"), &audit))
		coverageAudit.store(audit, std::memory_order_relaxed);
	ImGui::Text(T("menu.dx12.scene.caster_coverage_counts", "Covered: %llu | Unconfirmed: %llu"), static_cast<unsigned long long>(coveredCasterChecks.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(missingCasterChecks.load(std::memory_order_relaxed)));
	{
		int unify = int(runtimeUnificationRadius.load(std::memory_order_relaxed));
		int exclude = int(preparedExclusionRadius.load(std::memory_order_relaxed));
		ImGui::BeginDisabled(ReplacesShadowMaps());
		if (ImGui::SliderInt(T("menu.dx12.scene.runtime_unification_radius", "Runtime light unification radius (units)"), &unify, 0, int(DX12Native::kFullShadowRadiusMax), "%d", ImGuiSliderFlags_AlwaysClamp))
			runtimeUnificationRadius.store(DX12Native::SanitizeFullShadowRadius(uint32_t(unify)), std::memory_order_relaxed);
		if (ImGui::SliderInt(T("menu.dx12.scene.prepared_exclusion_radius", "Prepared light exclusion radius (units)"), &exclude, 0, int(DX12Native::kFullShadowRadiusMax), "%d", ImGuiSliderFlags_AlwaysClamp))
			preparedExclusionRadius.store(DX12Native::SanitizeFullShadowRadius(uint32_t(exclude)), std::memory_order_relaxed);
		ImGui::EndDisabled();
		ImGui::TextDisabled(T("menu.dx12.scene.observation_interval_stats", "Applied observation interval: %u frames"), NativeLLFObservationInterval());
		if (control.UsesNativeLLF()) {
			if (const auto frame = NativeLLF::Get().GetLatest()) {
				ImGui::Text("%s", I18n::GetSingleton()->Format("menu.dx12.scene.native_llf_counts",
														  { { "input", std::to_string(frame->inputCount) }, { "published", std::to_string(frame->sources.size()) },
															  { "prepared", std::to_string(frame->preparedCount) } },
														  "NativeLLF: {input} input | {published} published | {prepared} prepared")
									  .c_str());
				ImGui::Text("%s", I18n::GetSingleton()->Format("menu.dx12.scene.native_llf_group_counts",
														  { { "unified", std::to_string(frame->unifiedCount) }, { "excluded", std::to_string(frame->excludedCount) },
															  { "groupings", std::to_string(frame->groupingPublications) } },
														  "Unified: {unified} | Excluded: {excluded} | Grouping publications: {groupings}")
									  .c_str());
			}
		}
	}
	auto& enabled = debugRTLights;
	bool value = enabled.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.debug_native_lights", "Preview native lights"), &value))
		enabled.store(value, std::memory_order_relaxed);
	if (control.UsesNativeLLF()) {
		const char* views[]{ T("menu.dx12.scene.diag_off", "Off"), T("menu.dx12.scene.diag_distance", "Primary hit distance"),
			T("menu.dx12.scene.diag_identity", "Primary geometry identity"), T("menu.dx12.scene.diag_visibility", "Selected light raw visibility"),
			T("menu.dx12.scene.diag_coverage", "Raster and DXR coverage") };
		int mode = int(shadowDiagnosticMode.load(std::memory_order_relaxed));
		const int viewCount = IM_ARRAYSIZE(views) - int(!control.ExecutesRaytracedIllumination());
		if (ImGui::Combo(T("menu.dx12.scene.diag_view", "Shadow diagnostic overlay"), &mode, views, viewCount))
			shadowDiagnosticMode.store(uint32_t(mode), std::memory_order_relaxed);
		if (mode == kCoverageView)
			ImGui::TextWrapped("%s", T("menu.dx12.scene.diag_coverage_legend", "Green matches. Magenta means a missing DXR surface. Red means a hit behind the visible surface. Blue means an extra or closer DXR surface."));
		int light = int(shadowDiagnosticLight.load(std::memory_order_relaxed));
		if (ImGui::InputInt(T("menu.dx12.scene.diag_light", "Diagnostic shadow slot"), &light))
			shadowDiagnosticLight.store(uint32_t(std::clamp(light, 0, int(DX12Native::kMaxLightVisibilitySlots - 1))), std::memory_order_relaxed);
		const char* geometry[]{ T("menu.dx12.scene.diag_all", "All geometry"), T("menu.dx12.scene.diag_prepared", "Prepared rigid only"), T("menu.dx12.scene.diag_runtime", "Runtime rigid supplements only"), T("menu.dx12.scene.diag_dynamic", "Dynamic casters only") };
		int filter = int(shadowDiagnosticGeometry.load(std::memory_order_relaxed));
		if (ImGui::Combo(T("menu.dx12.scene.diag_geometry", "Diagnostic geometry isolation"), &filter, geometry, IM_ARRAYSIZE(geometry)))
			shadowDiagnosticGeometry.store(uint32_t(filter), std::memory_order_relaxed);
		bool receiverOnly = shadowDiagnosticReceiverOnly.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.diag_receiver_only", "Isolate primary receivers only"), &receiverOnly))
			shadowDiagnosticReceiverOnly.store(receiverOnly, std::memory_order_relaxed);
		if (filter != 0)
			ImGui::TextWrapped("%s", T("menu.dx12.scene.diag_isolation_warning", "Isolation changes native geometry participation. Restore All geometry after testing."));
		ImGui::Text("%s", T("menu.dx12.scene.diag_rejection_counts", "Runtime geometry rejected draw observations:"));
		const char* reasons[]{ "", T("menu.dx12.scene.reject_hidden", "Hidden"), T("menu.dx12.scene.reject_non_lighting", "Non-lighting"),
			T("menu.dx12.scene.reject_visual_effect", "Visual effect"), T("menu.dx12.scene.reject_billboard", "Billboard"),
			T("menu.dx12.scene.reject_blended", "Blended"), T("menu.dx12.scene.reject_unbaked_alpha", "Unbaked alpha"),
			T("menu.dx12.scene.reject_non_solid", "Non-solid") };
		for (size_t i = 1; i < geometryRejectionCounts.size(); ++i)
			ImGui::Text("%s: %llu", reasons[i], static_cast<unsigned long long>(geometryRejectionCounts[i].load(std::memory_order_relaxed)));
	}
}

bool DX12NativeScene::WantsLightPreview() const
{
	return IsNativeFrameReady() && debugRTLights.load(std::memory_order_relaxed) && globals::state && globals::state->IsDeveloperMode();
}

bool DX12NativeScene::WantsShadowDiagnostic() const
{
	return IsNativeFrameReady() && globals::state && globals::state->IsDeveloperMode() &&
	       shadowDiagnosticMode.load(std::memory_order_relaxed) != 0;
}

bool DX12NativeScene::WantsCoverage() const
{
	return shadowDiagnosticMode.load(std::memory_order_relaxed) == kCoverageView &&
	       globals::features::dx12Control.ExecutesRaytracedIllumination() && WantsShadowDiagnostic();
}

bool DX12NativeScene::IsOverlayVisible() const
{
	return WantsLightPreview() || WantsShadowDiagnostic();
}

void DX12NativeScene::DrawOverlay()
{
	if (!IsOverlayVisible() || globals::state->isMapMenuOpen)
		return;
	if (WantsShadowDiagnostic() && !WantsCoverage())
		DrawShadowDiagnostic();
	if (!WantsLightPreview())
		return;
	const auto mask = runtime->shadows.Get(globals::game::graphicsState->GetFrameCount());
	if (!mask || mask->debugLights.empty())
		return;
	const auto* viewport = ImGui::GetMainViewport();
	auto* draw = ImGui::GetForegroundDrawList();
	constexpr float markerRadius = ThemeManager::Constants::DX12_OVERLAY_LIGHT_MARKER_RADIUS;
	constexpr float labelOffset = ThemeManager::Constants::DX12_OVERLAY_LIGHT_LABEL_OFFSET;
	const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
	const ImU32 background = ImGui::GetColorU32(ImGuiCol_PopupBg);
	for (size_t i = 0; i < mask->debugLights.size(); ++i) {
		const auto& light = mask->debugLights[i];
		float2 uv;
		if (!Util::GetWorldFocusCoord(RE::NiPoint3{ light.position.x, light.position.y, light.position.z }, uv))
			continue;
		const ImVec2 point{ viewport->Pos.x + uv.x * viewport->Size.x, viewport->Pos.y + uv.y * viewport->Size.y };
		const char* source = i < mask->debugPreparedCount ? T("menu.dx12.scene.diag_marker_prepared", "P") : T("menu.dx12.scene.diag_marker_runtime", "R");
		const auto label = light.unifiedCount > 1 ?
		                       I18n::GetSingleton()->Format("menu.dx12.scene.diag_unified_label",
								   { { "count", std::to_string(light.unifiedCount) }, { "id", std::format("{:08X}", light.referenceID) }, { "index", std::to_string(i) } },
								   "DXR U x{count} {id} #{index}") :
		                       I18n::GetSingleton()->Format("menu.dx12.scene.diag_light_label",
								   { { "source", source }, { "id", std::format("{:08X}", light.referenceID) }, { "index", std::to_string(i) } },
								   "DXR {source} {id} #{index}");
		const ImVec2 text{ point.x + labelOffset, point.y - ImGui::GetTextLineHeight() * 0.5f };
		const auto size = ImGui::CalcTextSize(label.c_str());
		draw->AddCircleFilled(point, markerRadius, color);
		draw->AddRectFilled(text, ImVec2(text.x + size.x, text.y + size.y), background);
		draw->AddText(text, color, label.c_str());
	}
}

void DX12NativeScene::DrawShadowDiagnostic()
{
	const auto* viewport = ImGui::GetMainViewport();
	auto* draw = ImGui::GetForegroundDrawList();
	const ImVec2 origin = viewport->Pos;
	const auto& capture = runtime->shadows.GetDiagnostic();
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	const uint32_t mode = shadowDiagnosticMode.load(std::memory_order_relaxed);
	const uint32_t light = shadowDiagnosticLight.load(std::memory_order_relaxed);
	const uint32_t filter = shadowDiagnosticGeometry.load(std::memory_order_relaxed);
	const uint32_t mask = (filter == 0 ? 0xffu : filter) | (shadowDiagnosticReceiverOnly.load(std::memory_order_relaxed) ? 0x100u : 0u);
	if (!capture || capture->scope != shadowLightScope.load(std::memory_order_acquire) ||
		uint32_t(frame - capture->frame) > 8u || capture->light != light || capture->geometryMask != mask) {
		draw->AddText(ImVec2(origin.x + ThemeManager::Constants::DX12_OVERLAY_MARGIN_X, origin.y + ThemeManager::Constants::DX12_OVERLAY_HEADER_Y),
			ThemeManager::Constants::DX12_OVERLAY_WAITING_COLOR, T("menu.dx12.scene.diag_waiting", "DXR diagnostic: waiting for completed sample"));
		return;
	}
	const uint32_t columns = (capture->width + capture->stride - 1) / capture->stride;
	const uint32_t rows = (capture->height + capture->stride - 1) / capture->stride;
	const float sx = viewport->Size.x / float(capture->width), sy = viewport->Size.y / float(capture->height);
	const auto source = [&](const DX12Native::ShadowDiagnosticPixel& pixel) {
		return (pixel[3] & 0x80000000u) ? T("menu.dx12.scene.diag_instance_dynamic", "dynamic") :
		                                  (pixel[1] < capture->preparedInstances ? T("menu.dx12.scene.diag_instance_prepared", "prepared") :
																				   T("menu.dx12.scene.diag_instance_runtime", "runtime"));
	};
	for (uint32_t y = 0; y < rows; ++y) {
		for (uint32_t x = 0; x < columns; ++x) {
			const auto& pixel = capture->samples[size_t(y) * columns + x];
			const uint32_t state = pixel[3] & 0x7fffffffu;
			ImU32 color = IM_COL32(255, 0, 255, 220);
			if (state != 0) {
				if (mode == 1) {
					const int value = int(255.0f * std::clamp(std::log2(1.0f + std::bit_cast<float>(pixel[0])) / 12.0f, 0.0f, 1.0f));
					color = IM_COL32(value, value, value, 220);
				} else if (mode == 2) {
					const uint32_t hash = (pixel[1] * 0x9e3779b9u) ^ (pixel[2] * 0x85ebca6bu) ^ ((pixel[3] & 0x80000000u) ? 0x34a681d5u : 0u);
					color = IM_COL32(48 + (hash & 0xaf), 48 + ((hash >> 8) & 0xaf), 48 + ((hash >> 16) & 0xaf), 220);
				} else {
					color = state == 3 ? IM_COL32(0, 0, 0, 230) : state == 2 ? IM_COL32(255, 255, 255, 220) :
					                                                           IM_COL32(255, 175, 0, 220);
				}
			}
			const uint32_t px = x * capture->stride, py = y * capture->stride;
			draw->AddRectFilled(ImVec2(origin.x + px * sx, origin.y + py * sy),
				ImVec2(origin.x + std::min(px + capture->stride, capture->width) * sx,
					origin.y + std::min(py + capture->stride, capture->height) * sy),
				color);
		}
	}
	const auto header = I18n::GetSingleton()->Format("menu.dx12.scene.diag_header",
		{ { "frame", std::to_string(capture->frame) },
			{ "age", std::to_string(uint32_t(frame - capture->frame)) },
			{ "stride", std::to_string(capture->stride) },
			{ "light", std::to_string(capture->light) },
			{ "lightId", std::format("{:08X}", capture->lightReference) },
			{ "legend", mode == 3 ? T("menu.dx12.scene.diag_legend_visibility", "black occluded / white visible / amber not traced / magenta no receiver") :
									T("menu.dx12.scene.diag_legend_magenta", "magenta no receiver") } },
		"DXR diagnostic | frame {frame} ({age} old) | sample every {stride} px | slot {light} / {lightId} | {legend}");
	const auto text = [&](float y, const std::string& line) {
		const ImVec2 p(origin.x + ThemeManager::Constants::DX12_OVERLAY_MARGIN_X, origin.y + y);
		const auto size = ImGui::CalcTextSize(line.c_str());
		draw->AddRectFilled(p,
			ImVec2(p.x + size.x + ThemeManager::Constants::DX12_OVERLAY_TEXT_PADDING_X, p.y + size.y + ThemeManager::Constants::DX12_OVERLAY_TEXT_PADDING_Y),
			ThemeManager::Constants::DX12_OVERLAY_TEXT_BACKGROUND);
		draw->AddText(p, ThemeManager::Constants::DX12_OVERLAY_TEXT_COLOR, line.c_str());
	};
	text(ThemeManager::Constants::DX12_OVERLAY_HEADER_Y, header);
	const auto mouse = ImGui::GetMousePos();
	if (mouse.x >= origin.x && mouse.y >= origin.y && mouse.x < origin.x + viewport->Size.x && mouse.y < origin.y + viewport->Size.y && sx > 0 && sy > 0) {
		const uint32_t x = std::min(columns - 1, uint32_t((mouse.x - origin.x) / sx) / capture->stride);
		const uint32_t y = std::min(rows - 1, uint32_t((mouse.y - origin.y) / sy) / capture->stride);
		const auto& pixel = capture->samples[size_t(y) * columns + x];
		const uint32_t state = pixel[3] & 0x7fffffffu;
		if (state == 0) {
			text(ThemeManager::Constants::DX12_OVERLAY_SAMPLE_Y, T("menu.dx12.scene.diag_sample_no_receiver", "Sample: no primary receiver"));
		} else {
			auto detail = I18n::GetSingleton()->Format("menu.dx12.scene.diag_sample",
				{ { "x", std::to_string(x * capture->stride) },
					{ "y", std::to_string(y * capture->stride) },
					{ "hit", std::format("{:.2f}", std::bit_cast<float>(pixel[0])) },
					{ "source", source(pixel) },
					{ "instance", std::to_string(pixel[1]) },
					{ "geometry", std::to_string(pixel[2]) },
					{ "state", state == 3 ? T("menu.dx12.scene.diag_state_occluded", "occluded") :
							   state == 2 ? T("menu.dx12.scene.diag_state_visible", "visible") :
											T("menu.dx12.scene.diag_state_not_traced", "not traced") } },
				"Sample ({x}, {y}) | hit {hit} | {source} instance {instance} geometry {geometry} | {state}");
			const auto scene = runtime->acceleration.GetScene();
			if (!(pixel[3] & 0x80000000u) && scene && scene->scope == capture->scope && scene->geometryRevision == capture->geometryRevision &&
				scene->inputs && pixel[1] < scene->inputs->geometry.size()) {
				const auto& shape = scene->inputs->geometry[pixel[1]];
				detail += I18n::GetSingleton()->Format("menu.dx12.scene.diag_shape_detail",
					{ { "identity", std::format("{:016X}", shape->identity) }, { "alphaBaked", std::format("{}", shape->alphaBaked) },
						{ "primaryReceiver", std::format("{}", shape->primaryReceiver) }, { "shadowCaster", std::format("{}", shape->shadowCaster) } },
					" | shape {identity} | alpha baked {alphaBaked} | receiver {primaryReceiver} caster {shadowCaster}");
			}
			text(ThemeManager::Constants::DX12_OVERLAY_SAMPLE_Y, detail);
		}
	}
}

void DX12NativeScene::LoadSettings(json& input)
{
	const auto& profile = input;
	rtShadowsOverdrive.store(profile.value("RTShadowsOverdrive", SettingsDefaults::overdrive), std::memory_order_relaxed);
	staticLightGuides.store(profile.value("StaticLightGuides", SettingsDefaults::staticLightGuides), std::memory_order_relaxed);
	softShadows.store(profile.value("SoftShadows", SettingsDefaults::softShadows), std::memory_order_relaxed);
	const float softness = profile.value("ShadowSoftness", SettingsDefaults::shadowSoftness);
	shadowSoftness.store(std::isfinite(softness) ? std::clamp(softness, 0.0f, 1.0f) : SettingsDefaults::shadowSoftness, std::memory_order_relaxed);
	debugRTLights.store(profile.value("DebugNativeLights", SettingsDefaults::debugRTLights), std::memory_order_relaxed);
	uint32_t unify = profile.value("RuntimeUnificationRadius", SettingsDefaults::runtimeRadius);
	uint32_t exclude = profile.value("PreparedExclusionRadius", SettingsDefaults::preparedRadius);
	runtimeUnificationRadius.store(DX12Native::SanitizeFullShadowRadius(unify), std::memory_order_relaxed);
	preparedExclusionRadius.store(DX12Native::SanitizeFullShadowRadius(exclude), std::memory_order_relaxed);
	if (!runtime)
		runtime.emplace();
}

void DX12NativeScene::SaveSettings(json& output, const DX12NativeScene* instance)
{
	output = { { "DebugNativeLights", instance ? instance->debugRTLights.load(std::memory_order_relaxed) : SettingsDefaults::debugRTLights },
		{ "RuntimeUnificationRadius", instance ? instance->runtimeUnificationRadius.load(std::memory_order_relaxed) : SettingsDefaults::runtimeRadius },
		{ "PreparedExclusionRadius", instance ? instance->preparedExclusionRadius.load(std::memory_order_relaxed) : SettingsDefaults::preparedRadius },
		{ "StaticLightGuides", instance ? instance->staticLightGuides.load(std::memory_order_relaxed) : SettingsDefaults::staticLightGuides },
		{ "SoftShadows", instance ? instance->softShadows.load(std::memory_order_relaxed) : SettingsDefaults::softShadows },
		{ "ShadowSoftness", instance ? instance->shadowSoftness.load(std::memory_order_relaxed) : SettingsDefaults::shadowSoftness },
		{ "RTShadowsOverdrive", instance ? instance->RTShadowsOverdrive() : SettingsDefaults::overdrive } };
}

bool DX12NativeScene::AllowsNativeSceneWork() const
{
	return globals::features::dx12Control.UsesNativeLLF() && globals::shaderCache->IsEnabled();
}

bool DX12NativeScene::CanTraceNativeShadowsInCurrentCell() const
{
	if (globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))
		return false;
	const auto* cell = Util::GetPlayerCell();
	return cell && AllowsNativeSceneWork();
}

bool DX12NativeScene::IsNativeFrameReady() const
{
	return runtime && !globals::game::isVR && globals::features::dx12Control.IsActive() &&
	       !globals::features::dx12Resources().IsLoading() && globals::game::graphicsState &&
	       nativeReadyFrame.load(std::memory_order_acquire) == globals::game::graphicsState->GetFrameCount();
}

void DX12NativeScene::PostPostLoad()
{
	if (!globals::game::isVR && globals::features::dx12Control.UsesNativeLLF())
		ReverseZ::InstallCameraHooks();
}

bool DX12NativeScene::CanPrepareNativeFrame() const
{
	return globals::features::dx12Control.IsActive() && AllowsNativeSceneWork() &&
	       IsWorldCameraContext() && !globals::game::quitGame && !globals::features::dx12Resources().IsLoading() &&
	       globals::state->startupMenuInitializationComplete.load(std::memory_order_acquire) && CanTraceNativeShadowsInCurrentCell();
}

void DX12NativeScene::OnFrameJitterReady()
{
	if (!runtime)
		return;
	ZoneScopedN("NativeLLF::WorldJitterReady");
	if (!CanPrepareNativeFrame() || renderOwnerThread.load(std::memory_order_acquire) != GetCurrentThreadId())
		return;
	const auto frame = globals::game::graphicsState->GetFrameCount();
	TracyPlot("NativeLLF.cameraJitterFrame", int64_t(frame));
	if (shadowBackend)
		PrewarmShadowResources(frame, shadowLightScope.load(std::memory_order_acquire));
}

void DX12NativeScene::OnWorldCameraBuilt(const DX12Native::CameraStateEntry& entry, bool jittered)
{
	if (!runtime)
		return;
	ZoneScopedN("NativeLLF::WorldCameraBuilt");
	if (!IsWorldCameraContext())
		return;
	if (!jittered && worldCameraObservation.frame == globals::game::graphicsState->GetFrameCount() &&
		worldCameraObservation.jittered)
		return;
	RecordWorldCamera(entry, jittered);
	TracyPlot("NativeLLF.cameraBuiltFrame", int64_t(worldCameraObservation.frame));
}

void DX12NativeScene::OnWorldCameraPublished()
{
	if (!runtime)
		return;
	ZoneScopedN("NativeLLF::WorldCameraPublished");
	if (!RecordPublishedWorldCamera())
		return;
	TracyPlot("NativeLLF.cameraPublishedFrame", int64_t(worldCameraObservation.frame));
	if (!CanPrepareNativeFrame() || cameraPublicationInProgress || preparingNativeFrame ||
		renderOwnerThread.load(std::memory_order_acquire) != GetCurrentThreadId() || Util::IsFirstPersonPass())
		return;
	const auto frame = globals::game::graphicsState->GetFrameCount();
	if (!FreshWorldCameraObservation(frame) || (boundCurrent && boundCurrent->frame == frame))
		return;
	struct Guard
	{
		Guard() { cameraPublicationInProgress = true; }
		~Guard() { cameraPublicationInProgress = false; }
	} guard;
	if (preparedNativeFrame != frame) {
		if (globals::features::dx12Resources().IsActive())
			globals::features::dx12Resources().PreShadowMaps();
		PrepareNativeFrame();
		if (!IsNativeFrameReady())
			return;
		NativeLLF::Get().ObserveFrame(frame);
		if (NativeLLF::Get().AcquireFrame(frame, false))
			NativeLLF::GetRenderer().PrepareClusters();
	}
	DispatchNativeVisibility();
}

void DX12NativeScene::PrepareLoadingScene(std::shared_ptr<const DX12::Grid> grid)
{
	if (!runtime)
		return;
	ApplyPendingLoadingReset();
	if (!grid || !globals::features::dx12Resources().IsLoading() || !globals::features::dx12Control.IsActive() || !AllowsNativeSceneWork() ||
		!globals::d3d::device || !globals::d3d::context ||
		!std::ranges::any_of(grid->resident, [](const auto& tile) { return tile && !tile->shapes.empty(); }))
		return;
	if (globals::features::dx12Control.ExecutesRaytracedIllumination()) {
		const auto settings = globals::features::dx12Control.GetIlluminationSettings();
		if (!settings.NeedsPrimaryDepth() &&
			!shadowDiagnosticMode.load(std::memory_order_relaxed))
			return;
	}
	nativeSessionStarted = true;
	if (runtime->acceleration.Start(globals::d3d::device, globals::d3d::context))
		runtime->acceleration.RequestStaged(std::move(grid));
}

bool DX12NativeScene::EnsureShadowBackend()
{
	if (shadowBackend)
		return true;
	if (!backend) {
		std::string reason;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
		if (!backend) {
			const auto previous = shadowBackendFailure.load(std::memory_order_acquire);
			if (!previous || *previous != reason) {
				logger::error("[DX12NativeScene] Native shadow backend unavailable: {}", reason);
				shadowBackendFailure.store(std::make_shared<const std::string>(std::move(reason)), std::memory_order_release);
			}
			return false;
		}
		shadowBackendFailure.store(nullptr, std::memory_order_release);
	}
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
		logger::warn("[DX12NativeScene] Dedicated compute queue unavailable; using direct queue for native visibility");
	}
	shadowBackend = std::move(native);
	return true;
}

void DX12NativeScene::LatchIllumination()
{
	if (!globals::game::graphicsState)
		return;
	const auto frame = globals::game::graphicsState->GetFrameCount();
	if (settingsFrame == frame)
		return;
	settingsFrame = frame;
	frameIllumination = globals::features::dx12Control.GetIlluminationSettings();
	const auto& direct = frameIllumination.direct;
	if (!direct.enabled) {
		directLighting.Reset();
		glowingSurfaces.Reset();
	} else if (!direct.shadows && globals::game::tes) {
		directLighting.SubmitUnshadowed(frame);
	} else {
		directLighting.EndUnshadowed();
	}
	perLightVisibility.store(direct.shadows && (!direct.enabled || directLighting.Failed()), std::memory_order_relaxed);
}

void DX12NativeScene::PreShadowMaps()
{
	if (!runtime)
		return;
	if (globals::features::dx12Control.ExecutesRaytracedIllumination()) {
		const DX12Native::IlluminationOutputs none;
		none.BindWater();
		none.BindForward();
	}
	const auto& control = globals::features::dx12Control;
	if (control.ExecutesRaytracedIllumination() && globals::game::graphicsState) {
		const auto frame = globals::game::graphicsState->GetFrameCount();
		LatchIllumination();
		if (rejectedCameraFrame != frame)
			directLighting.Bind(frame);
		else
			directLighting.BindPixel(globals::d3d::context, frame);
	}
	ZoneScopedN("NativeLLF::PreShadowMapsBoundary");
	if (!globals::game::isVR && globals::features::dx12Control.UsesNativeLLF())
		renderOwnerThread.store(GetCurrentThreadId(), std::memory_order_release);
	PrepareNativeFrame();
}

DX12Native::ShadowTraceControls DX12NativeScene::ShadowControls(bool overdrive) const
{
	const bool illuminationMode = globals::features::dx12Control.ExecutesRaytracedIllumination();
	const auto& direct = frameIllumination.direct;
	const bool fallback = illuminationMode && UsesPerLightVisibility();
	constexpr uint32_t kMaxShadowHistory = 8u;
	auto filter = direct.filter;
	filter.historyFrames = std::min(filter.historyFrames, kMaxShadowHistory);
	if (direct.mode == DX12::ReconstructionMode::Off) {
		filter.spatialStrength = filter.historyWeight = 0.f;
		filter.historyFrames = 0;
	}
	return {
		.shareReceiver = shareReceiver,
		.materials = illuminationMode && frameIllumination.NeedsMaterials(),
		.illumination = illuminationMode,
		.stochastic = fallback && direct.stochastic,
		.emitterRadius = fallback ? direct.lampSize : 0.f,
		.dominantLight = fallback ? dominantLight : float4{},
		.shadowTrace = { .quarter = fallback && direct.mode == DX12::ReconstructionMode::Performance },
		.shadowNative = filter,
		.resetHistory = illuminationMode && globals::state->ShouldResetHistory(),
		.reach = DX12Native::StaticShadowReach(overdrive),
		.staticLightGuides = staticLightGuides.load(std::memory_order_relaxed),
		.softness = !illuminationMode && softShadows.load(std::memory_order_relaxed) ? shadowSoftness.load(std::memory_order_relaxed) : 0.0f
	};
}

void DX12NativeScene::PrewarmShadowResources(uint32_t frame, uint32_t scope)
{
	if (!shadowBackend || !scope || !globals::state || (!UsesPerLightVisibility() && !shareReceiver))
		return;
	const auto [viewportWidth, viewportHeight] = WorldRenderExtent();
	const auto inventory = UsesPerLightVisibility() ? NativeLLF::Get().GetLatest() : nullptr;
	runtime->shadows.Prepare(*shadowBackend, viewportWidth, viewportHeight,
		inventory && inventory->scope == scope && (!shareReceiver || !inventory->shadowEmitters.empty() || dominantLight != float4{}) ?
			inventory : nullptr, frame, shareReceiver, globals::features::dx12Control.ExecutesRaytracedIllumination(),
		globals::features::dx12Control.ExecutesRaytracedIllumination() &&
			frameIllumination.NeedsMaterials());
	if (inventory && inventory->scope == scope && !inventory->shadowEmitters.empty()) {
		const auto controls = ShadowControls(inventory->rtShadowsOverdrive);
		if (controls.UsesStaticGuides())
			runtime->shadows.PrewarmStaticGuides(*shadowBackend, runtime->acceleration.GetScene(), inventory, frame, controls);
	}
}

void DX12NativeScene::PrepareNativeFrame()
{
	if (!runtime)
		return;
	if (preparingNativeFrame)
		return;
	struct Guard
	{
		bool& active;
		Guard(bool& value) : active(value) { active = true; }
		~Guard() { active = false; }
	} guard{ preparingNativeFrame };
	if (globals::game::isVR || !globals::features::dx12Control.IsActive()) {
		OnRuntimeDisabled();
		return;
	}
	ApplyPendingLoadingReset();
	if (globals::features::dx12Resources().IsLoading() || !globals::state || !globals::game::graphicsState ||
		!globals::state->startupMenuInitializationComplete.load(std::memory_order_acquire) ||
		(globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))) {
		nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
		return;
	}
	if (!CanTraceNativeShadowsInCurrentCell()) {
		if (nativeSessionStarted)
			OnRuntimeDisabled();
		return;
	}
	nativeSessionStarted = true;
	if (globals::features::dx12Control.ExecutesRaytracedIllumination())
		CollectVisibility(false);
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	auto grid = globals::features::dx12Resources().GetGrid();
	if (!grid || !grid->requested.front().scope) {
		nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
		shadowLightScope.store(0, std::memory_order_release);
		return;
	}
	const uint32_t scope = grid->requested.front().scope;
	const auto location = Util::GetPlayerSpatialLocation();
	if (!location || !location->cell->IsAttached() || (location->cell->IsExteriorCell() && !location->worldspace) ||
		scope != (location->worldspace ? location->worldspace->GetFormID() : location->cell->GetFormID())) {
		nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
		shadowLightScope.store(0, std::memory_order_release);
		return;
	}
	shadowLightScope.store(scope, std::memory_order_release);
	nativeReadyFrame.store(frame, std::memory_order_release);
	if (preparedNativeFrame == frame && preparedNativeScope == scope)
		return;
	preparedNativeFrame = frame;
	preparedNativeScope = scope;
	const bool indirect = globals::features::dx12Control.ExecutesRaytracedIllumination();
	if (indirect) {
		const bool scopeChanged = illuminationScope && illuminationScope != scope;
		if (scopeChanged) {
			RetireNativeVisibility();
			directLighting.Reset();
			illumination.Reset();
			glowingSurfaces.Reset();
			settingsFrame = directRetryFrame = UINT32_MAX;
			directReceiverValue = attemptedReceiverValue = 0;
		}
		illuminationScope = scope;
		LatchIllumination();
		if (scopeChanged)
			directLighting.Bind(frame);
		const auto& direct = frameIllumination.direct;
		const bool available = direct.enabled && !directLighting.Failed();
		const bool resolveSurfaces = frameIllumination.NeedsMaterials() || frameIllumination.TraceAO();
		shareReceiver = frameIllumination.NeedsPrimaryDepth() || WantsShadowDiagnostic() || (available && direct.shadows);
		dominantLight = float4{};
		if (UsesPerLightVisibility() && direct.dominantLight && location->worldspace && globals::game::smState) {
			auto* node = globals::game::smState->shadowSceneNode[0];
			const auto* sun = node ? node->GetRuntimeData().sunLight : nullptr;
			if (auto* light = sun ? skyrim_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr) {
				const auto& dir = light->GetWorldDirection();
				float3 toward{ -dir.x, -dir.y, -dir.z };
				if (const auto length = toward.Length(); std::isfinite(length) && length > Util::kMinimumAxisLength) {
					toward /= length;
					dominantLight = float4(toward.x, toward.y, toward.z, DX12Native::SunSpread(direct.sunSoftness));
				}
			}
		}
		if (!resolveSurfaces)
			illumination.Reset();
		else
			illumination.RetireCompleted();
		directLighting.RetireCompleted();
		const bool primary = shareReceiver || UsesPerLightVisibility();
		needWorld = primary || (direct.enabled && direct.glowLamps);
		if (!primary) {
			RetireNativeVisibility();
			runtime->shadows.BeginFrame(frame, true);
			if (needWorld) {
				runtime->geometryCapture.Flush();
				if (!characterCasters)
					characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>(true);
				characterCasters->PrepareEmitters(frame, scope, *grid);
				glowingSurfaces.Update(nullptr, characterCasters->GlowingMovers(frame, scope), scope, frame, grid);
			}
			return;
		}
	}
	runtime->geometryCapture.Flush();
	const auto moverGrid = indirect ? grid : nullptr;
	if (runtime->acceleration.Start(globals::d3d::device, globals::d3d::context)) {
		if (indirect)
			grid = illuminationWorld.Attach(std::move(grid));
		runtime->acceleration.Request(std::move(grid));
	}
	if (globals::features::dx12Control.UsesNativeLLF() && EnsureShadowBackend()) {
		PrewarmShadowResources(frame, scope);
		if (!characterCasters)
			characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>(globals::features::dx12Control.ExecutesRaytracedIllumination());
		characterCasters->Prepare(*backend, frame, scope,
			DX12::kCharacterUpdateInterval, DX12::kCharacterUpdateInterval, moverGrid.get());
	}
}

void DX12NativeScene::OnOpaqueRasterReady()
{
	if (!runtime)
		return;
	const bool boundThisFrame = boundCurrent && globals::game::graphicsState && boundCurrent->frame == globals::game::graphicsState->GetFrameCount();
	DispatchNativeVisibility(globals::features::dx12Control.ExecutesRaytracedIllumination() && !boundThisFrame);
	if (IsNativeFrameReady() && (needWorld || !globals::features::dx12Control.ExecutesRaytracedIllumination()))
		runtime->geometryCapture.Flush();
	if (globals::game::graphicsState && globals::features::dx12Control.UsesNativeLLF()) {
		const auto frame = globals::game::graphicsState->GetFrameCount();
		BindNativeVisibility(frame);
		if (IsNativeFrameReady()) {
			PrewarmShadowResources(frame + 1u, shadowLightScope.load(std::memory_order_acquire));
			if ((shareReceiver || UsesPerLightVisibility()) && globals::features::dx12Control.ExecutesRaytracedIllumination())
				illuminationWorld.Capture(frame, frameIllumination);
		}
	}
}

void DX12NativeScene::UpdateRasterAO(bool compositeReady, bool primaryReady, bool tracedAOReady)
{
	const bool replace = frameIllumination.ReplacesVanillaAO(compositeReady, primaryReady, tracedAOReady) &&
	                     IsWorldCameraContext() && !globals::state->IsFlatWorldMapOpen();
	if (!replace && !suppressedAO)
		return;
	// Match ScreenSpaceGI's live switch without touching the INI or the fog/depth shaders.
	auto* manager = RE::ImageSpaceManager::GetSingleton();
	auto* sao = manager ? manager->GetRuntimeData().BSImagespaceShaderISSAOBlurH : nullptr;
	if (sao != suppressedAO)
		suppressedAO = nullptr;
	if (replace && sao && sao->enableSAO) {
		suppressedAO = sao;
		sao->enableSAO = false;
	} else if (!replace && suppressedAO) {
		sao->enableSAO = true;
		suppressedAO = nullptr;
	}
}

ID3D11ShaderResourceView* DX12NativeScene::IlluminationDepth()
{
	if (!IsNativeFrameReady() || !IsWorldCameraContext() || !backend || !shareReceiver || illumination.Failed())
		return nullptr;
	const auto frame = globals::game::graphicsState->GetFrameCount();
	const auto scope = shadowLightScope.load(std::memory_order_acquire);
	const auto [width, height] = WorldRenderExtent();
	const auto* camera = FreshWorldCameraObservation(frame);
	const bool sharedFrame = camera && rejectedCameraFrame != frame && boundCurrent && boundCurrent->frame == frame &&
		(SameOfferCamera(*camera, visibilityOfferCamera) ||
			runtime->shadows.Matches(frame, DX12Native::BuildWorldCameraFrameBuffer(camera->entry), width, height)) && boundCurrent->scene &&
	                         boundCurrent->scene->scope == scope && boundCurrent->width == width && boundCurrent->height == height;
	const bool valid = sharedFrame && scope && boundCurrent->receiverDepth && boundCurrent->scene->acceleration;
	TracyPlot("DX12.Illumination.SharedReceiver", int64_t(valid));
	return valid ? boundCurrent->receiverDepth->srv : nullptr;
}

DX12Native::IlluminationPass* DX12NativeScene::SubmitIllumination(DX12Native::IlluminationInputs inputs)
{
	if (!frameIllumination.NeedsMaterials() && !frameIllumination.TraceAO())
		return nullptr;
	inputs.receiverDepth = IlluminationDepth();
	if (!inputs.receiverDepth)
		return nullptr;
	const auto frame = boundCurrent->frame;
	inputs.width = boundCurrent->width;
	inputs.height = boundCurrent->height;
	inputs.primary = boundCurrent;
	inputs.cutouts = boundCurrent->cutouts;
	inputs.camera = &boundCurrent->camera;
	inputs.clearances = directLighting.Clearances(frame);
	inputs.visibility = &directLighting;
	return illumination.Submit(*backend, inputs, frameIllumination, boundCurrent->scene, boundCurrent->characters) ? &illumination : nullptr;
}

void DX12NativeScene::DispatchNativeVisibility(bool finalConsumer)
{
	if (!runtime || globals::game::isVR || !globals::features::dx12Control.UsesNativeLLF())
		return;
	if (!globals::game::graphicsState || !globals::state || globals::state->isMapMenuOpen ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return;
	if (!IsNativeFrameReady() || (!UsesPerLightVisibility() && !shareReceiver))
		return;

	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	const auto [viewportWidth, viewportHeight] = WorldRenderExtent();
	const auto observation = FreshWorldCameraObservation(frame);
	const bool illuminationMode = globals::features::dx12Control.ExecutesRaytracedIllumination();
	if (illuminationMode && (rejectedCameraFrame == frame || !observation || !viewportWidth || !viewportHeight))
		return;
	// A speculative traversal would lock the old pose before this frame's moving player can be published.
	if (illuminationMode && !finalConsumer && frameIllumination.direct.characterReceivers &&
		characterCasters && !runtime->shadows.HasOffer(frame) && characterCasters->PendingPlayerMotion(frame))
		return;
	if (finalConsumer && characterCasters)
		characterCasters->HarvestActorWork(shadowLightScope.load(std::memory_order_acquire));
	const bool moversChanged = finalConsumer && characterCasters &&
	                           (tracedMoverRevision != characterCasters->MoverRevision() || tracedActorRevision != characterCasters->ActorRevision());
	if (illuminationMode && runtime->shadows.HasOffer(frame)) {
		const bool sameExtent = visibilityOfferWidth == viewportWidth && visibilityOfferHeight == viewportHeight;
		const bool compatible = sameExtent && (SameOfferCamera(*observation, visibilityOfferCamera) ||
			runtime->shadows.Matches(frame, DX12Native::BuildWorldCameraFrameBuffer(observation->entry), viewportWidth, viewportHeight));
		if (compatible && (!moversChanged || boundCurrent))
			return;
		// A running traversal owns its pose until every reader retires. Only a queued offer can be replaced.
		const bool withdrawn = !boundCurrent && runtime->shadows.WithdrawReceiver(frame);
		TracyPlot("DX12.Illumination.OfferWithdrawn", int64_t(withdrawn));
		TracyPlot("DX12.Illumination.LateMover", int64_t(moversChanged));
		TracyPlot("DX12.Illumination.OfferReason", int64_t(!sameExtent ? 1 : !compatible ? 2 : 3));
		if (!withdrawn) {
			if (!compatible) {
				TracyPlot("NativeLLF.visibilityCameraMismatch", int64_t(1));
				rejectedCameraFrame = frame;
				RetireNativeVisibility();
			}
			return;
		}
	}
	if (observation && runtime->shadows.HasOffer(frame) && visibilityOfferWidth == viewportWidth && visibilityOfferHeight == viewportHeight &&
		SameOfferCamera(*observation, visibilityOfferCamera) && (!moversChanged || (boundCurrent && boundCurrent->frame == frame)))
		return;
	ZoneScopedN("DX12NativeScene::DispatchPrimaryVisibility");
	if (boundCurrent && boundCurrent->frame != frame)
		RetireNativeVisibility();
	runtime->shadows.BeginFrame(frame);
	const auto camera = observation ? std::optional{ DX12Native::BuildWorldCameraFrameBuffer(observation->entry) } : std::nullopt;
	if (camera && runtime->shadows.Matches(frame, *camera, viewportWidth, viewportHeight) && (!moversChanged || boundCurrent)) {
		return;
	}
	if (runtime->shadows.Get(frame) && !moversChanged) {
		TracyPlot("NativeLLF.visibilityCameraMismatch", int64_t(1));
	}
	if (boundCurrent)
		RetireNativeVisibility();
	runtime->shadows.Discard(frame);
	if (!viewportWidth || !viewportHeight)
		return runtime->shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::ViewportMismatch);
	if (!camera)
		return runtime->shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoCamera);
	runtime->shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::None);

	const bool mask = UsesPerLightVisibility();
	const auto nativeFrame = mask ? NativeLLF::Get().AcquireFrame(frame, finalConsumer) : nullptr;
	const auto built = runtime->acceleration.GetScene();
	if (!built || !built->acceleration || built->scope != shadowLightScope.load(std::memory_order_acquire) ||
		(mask && (!nativeFrame || nativeFrame->scope != built->scope)))
		return runtime->shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoScene);
	if (nativeFrame && (nativeFrame->sources.empty() || (globals::features::dx12Control.ExecutesRaytracedIllumination() && nativeFrame->shadowEmitters.empty()))) {
		if (!shareReceiver && dominantLight == float4{})
			return runtime->shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoLights);
	}

	if (!EnsureShadowBackend())
		return;

	if (!characterCasters)
		characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>(globals::features::dx12Control.ExecutesRaytracedIllumination());
	const bool developer = globals::state && globals::state->IsDeveloperMode();
	const bool auditMovers = developer && globals::features::dx12Control.ExecutesRaytracedIllumination() &&
	                         coverageAudit.load(std::memory_order_relaxed);
	characterCasters->Publish(*backend, frame, built->scope,
		DX12::kCharacterUpdateInterval, DX12::kCharacterUpdateInterval, auditMovers,
		illuminationMode ? frameIllumination.direct.CharacterMask() : DX12Native::kMovingGeometry);
	if (illuminationMode && characterCasters->IncompleteSnapshot())
		return runtime->shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoFreeSlot);
	auto characters = characterCasters->Get(frame, built->scope);
	const uint32_t filter = developer ? shadowDiagnosticGeometry.load(std::memory_order_relaxed) : 0;
	auto controls = ShadowControls(nativeFrame && nativeFrame->rtShadowsOverdrive);
	if (controls.illumination && (!nativeFrame || nativeFrame->shadowEmitters.empty()) && dominantLight == float4{}) {
		controls.shadowTrace.quarter = false;
		controls.shadowTrace.checkerboard = false;
	}
	controls.viewportWidth = viewportWidth;
	controls.viewportHeight = viewportHeight;
	controls.captureDebugLights = mask && WantsLightPreview();
	controls.debugPreparedCount = nativeFrame ? nativeFrame->preparedShadowCount : 0u;
	controls.diagnosticLight = shadowDiagnosticLight.load(std::memory_order_relaxed);
	controls.diagnosticGeometryMask = (filter == 0 ? 0xffu : filter) | (developer && shadowDiagnosticReceiverOnly.load(std::memory_order_relaxed) ? 0x100u : 0u);
	controls.diagnosticOverlay = WantsShadowDiagnostic() && !WantsCoverage();
	controls.characters = std::move(characters);
	runtime->shadows.Dispatch(*shadowBackend, *camera, built, nativeFrame, frame, controls);
	const bool offered = runtime->shadows.Matches(frame, *camera, viewportWidth, viewportHeight);
	tracedInventoryRevision = offered && nativeFrame ? nativeFrame->revision : 0;
	tracedMoverRevision = offered ? characterCasters->MoverRevision() : 0;
	tracedActorRevision = offered ? characterCasters->ActorRevision() : 0;
	if (offered && observation) {
		visibilityOfferCamera = *observation;
		visibilityOfferWidth = viewportWidth;
		visibilityOfferHeight = viewportHeight;
	}
#ifdef TRACY_ENABLE
	if (offered && dispatchOfferFrame != frame) {
		if (const auto tick = Util::GetQpcTicks(); tick > 0) {
			dispatchOfferFrame = frame;
			dispatchOfferQpc = tick;
		}
		TracyPlot("NativeLLF.cameraDispatchFrame", int64_t(frame));
	}
#endif
}

std::function<void()> DX12NativeScene::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	if (!globals::features::dx12Control.IsActive() || globals::game::isVR ||
		!pass || !pass->geometry ||
		!IsNativeFrameReady() ||
		!globals::state || globals::state->isMapMenuOpen ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return nullptr;
	if (globals::features::dx12Control.ExecutesRaytracedIllumination() && !needWorld)
		return nullptr;
	if (!pass->shaderProperty || pass->shaderProperty != pass->geometry->GetGeometryRuntimeData().shaderProperty.get() ||
		!DX12Native::IsLightingProperty(pass->shaderProperty, true))
		return nullptr;
	ObserveRigidCasterReady(*pass->geometry, globals::game::graphicsState->GetFrameCount(), pass->shaderProperty);
	AuditCasterCoverage(*pass->geometry);
	return nullptr;
}

void DX12NativeScene::ObserveRigidCasterReady(RE::BSGeometry& geometry, uint32_t frame, const RE::BSShaderProperty* verifiedProperty)
{
	auto* tri = geometry.AsTriShape();
	if (!tri || geometry.AsDynamicTriShape()) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		return;
	}
	const auto& geometryRuntime = geometry.GetGeometryRuntimeData();
	const auto* data = geometryRuntime.rendererData;
	if (geometryRuntime.skinInstance || !data) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		return;
	}
	const bool indirect = globals::features::dx12Control.ExecutesRaytracedIllumination();
	const bool gpuOnly = !data->rawVertexData || !data->rawIndexData;
	if (gpuOnly) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		if (!indirect || !DX12Native::NeedsWorldReadback(data->rawVertexData, data->rawIndexData, data->vertexBuffer, data->indexBuffer))
			return;
	}
	DX12Native::GeometryParticipation participation{};
	const auto classify = [&] {
		participation = DX12Native::ClassifyGeometryWithRuntime(geometry, geometryRuntime, false, false, frame,
			verifiedProperty && geometryRuntime.shaderProperty.get() == verifiedProperty);
		// Only the streamed snapshot knows which LOD segments are active.
		if (indirect && !participation && DX12Native::IsIlluminationLod(geometry)) {
			runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
			return false;
		}
		if (indirect)
			participation = DX12Native::ExtendIlluminationCoverage(geometry, participation, frame, Util::IsInterior());
		if (!participation) {
			if (globals::state && globals::state->IsDeveloperMode())
				geometryRejectionCounts[size_t(participation.rejection)].fetch_add(1, std::memory_order_relaxed);
			runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
			return false;
		}
		return true;
	};
	if (!indirect && !classify())
		return;
	const auto counts = tri->GetTrishapeRuntimeData();
	const auto& world = geometry.world;
	std::array<float, 13> pose{ world.scale, world.translate.x, world.translate.y, world.translate.z };
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			pose[4 + 3 * row + col] = world.rotate.entry[row][col];
	auto desc = geometryRuntime.vertexDesc;
	const uint32_t stride = desc.GetSize();
	auto heldKey = DX12Native::MakeHeldGeometryKey(reinterpret_cast<std::uintptr_t>(&geometry),
		reinterpret_cast<std::uintptr_t>(geometry.name.c_str()), pose, counts.vertexCount, counts.triangleCount,
		0,
		{ reinterpret_cast<uintptr_t>(geometryRuntime.rendererData->rawVertexData), reinterpret_cast<uintptr_t>(geometryRuntime.rendererData->rawIndexData),
			reinterpret_cast<uintptr_t>(geometry.parent), reinterpret_cast<uintptr_t>(geometryRuntime.shaderProperty.get()) },
		stride);
	const auto grid = globals::features::dx12Resources().GetGrid();
	// Skip repeated classification only while the full key, capture scope
	// and prepared revision remain valid for this draw.
	struct KnownDraw
	{
		uint32_t frame;
		uintptr_t object;
		uint8_t participation;
	};
	constexpr size_t kKnownDraws = 1024;
	KnownDraw* known = nullptr;
	if (indirect && !gpuOnly && grid && verifiedProperty && verifiedProperty == geometryRuntime.shaderProperty.get()) {
		static thread_local std::array<KnownDraw, kKnownDraws> draws{};
		known = &draws[DX12Native::HeldGeometryCache::SetOf(heldKey) % kKnownDraws];
		if (known->frame == frame && known->object == heldKey.object) {
			heldKey.participation = known->participation;
			if (runtime->geometryCapture.Holds(heldKey, *grid))
				return;
		}
	}
	if (indirect && !classify())
		return;
	heldKey.participation = uint8_t(participation.receiver) | (uint8_t(participation.caster) << 1);
	if (!gpuOnly && grid && runtime->geometryCapture.Holds(heldKey, *grid)) {
		if (known)
			*known = { frame, heldKey.object, heldKey.participation };
		return;
	}
	if (characterCasters && characterCasters->SkipRepeatedMoverObservation(geometry, frame,
								shadowLightScope.load(std::memory_order_acquire), participation))
		return;
	bool ancestryRead = false;
	auto* reference = Util::FindSceneOwner(&geometry, false, &ancestryRead);
	if (!ancestryRead)
		return;
	if (grid && grid->wholeCell && reference) {
		const auto* cell = reference->GetParentCell();
		if (cell && cell->GetFormID() != grid->requested.front().scope)
			return;
	}
	const bool actorOwned = reference && reference->IsActor();
	if (reference && (actorOwned || reference->IsDynamicForm() || (indirect && DX12Native::IsPlacedMover(reference->GetBaseObject())))) {
		if (!actorOwned && globals::features::dx12Control.UsesNativeLLF() && globals::game::graphicsState) {
			const uint32_t scope = shadowLightScope.load(std::memory_order_acquire);
			if (scope) {
				if (!characterCasters)
					characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>(globals::features::dx12Control.ExecutesRaytracedIllumination());
				characterCasters->ObserveRigidMover(geometry, frame, scope, true, &participation,
					indirect ? reference->GetHandle() : RE::ObjectRefHandle{});
			}
		}
		return;
	}
	if (gpuOnly || !desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX))
		return;
	if (stride < 16 || stride > 256 || !counts.vertexCount || !counts.triangleCount ||
		counts.vertexCount > 65535 || counts.triangleCount > 65535)
		return;

	if (grid && !DX12::MayTakeRuntimeShape(*grid, geometry.worldBound)) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		return;
	}

	const auto* file = reference ? reference->GetFile(0) : nullptr;
	const std::string_view filename = file ? file->GetFilename() : std::string_view{};
	DX12Native::RuntimeGeometryCandidate candidate;
	candidate.referenceKey = reference && !filename.empty() ?
	                             std::format("{:06X}:{}", reference->GetLocalFormID(), filename) :
	                             std::format("render:{:016X}", reinterpret_cast<std::uintptr_t>(&geometry));
	candidate.shapeName = geometry.name.empty() ? "<unnamed>" : geometry.name.c_str();
	candidate.objectIdentity = reinterpret_cast<std::uintptr_t>(&geometry);
	candidate.parentIdentity = reinterpret_cast<uintptr_t>(geometry.parent);
	candidate.propertyIdentity = reinterpret_cast<uintptr_t>(geometryRuntime.shaderProperty.get());
	if (reference)
		candidate.source = DX12::ReadPlacement(*reference, &geometry);
	if (indirect)
		candidate.illuminationGeometry = &geometry;
	candidate.primaryReceiver = participation.receiver;
	candidate.shadowCaster = participation.caster;
	candidate.heldKey = heldKey;
	candidate.stride = stride;
	candidate.vertexCount = counts.vertexCount;
	candidate.triangleCount = counts.triangleCount;
	candidate.vertices = geometryRuntime.rendererData->rawVertexData;
	candidate.indices = geometryRuntime.rendererData->rawIndexData;
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			candidate.transform[4 * row + col] = pose[4 + 3 * row + col] * pose[0];
	candidate.transform[3] = pose[1];
	candidate.transform[7] = pose[2];
	candidate.transform[11] = pose[3];
	runtime->geometryCapture.Observe(candidate, frame, grid);
}

void DX12NativeScene::OnLoadingMenuEvent(bool opening)
{
	if (!runtime)
		return;
	if (opening)
		loadingResetPending.store(true, std::memory_order_release);
}

void DX12NativeScene::OnSceneTransitionReset(bool a_opening)
{
	if (!runtime)
		return;
	if (a_opening)
		ApplyPendingLoadingReset();
}

void DX12NativeScene::ApplyPendingLoadingReset()
{
	if (!runtime || !loadingResetPending.exchange(false, std::memory_order_acq_rel))
		return;
	ResetNativeFrameState();
	if (characterCasters)
		characterCasters->Reset();
	if (nativeSessionStarted) {
		runtime->shadows.Reset();
		runtime->acceleration.Reset();
		runtime->geometryCapture.Reset();
	}
}

void DX12NativeScene::ResetNativeFrameState()
{
	illuminationWorld.Reset();
	illumination.Reset();
	directLighting.Reset();
	glowingSurfaces.Reset();
	directReceiverValue = attemptedReceiverValue = 0;
	settingsFrame = rejectedCameraFrame = glowFrame = directRetryFrame = UINT32_MAX;
	illuminationScope = 0;
	glowRevision = 0;
	needWorld = false;
	shareReceiver = false;
	perLightVisibility.store(true, std::memory_order_relaxed);
	dominantLight = float4{};
	nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
	shadowLightScope.store(0, std::memory_order_release);
	NativeLLF::GetRenderer().ResetClusterPublication();
	RetireNativeVisibility();
	CollectVisibility(true);
	preparedNativeFrame = UINT32_MAX;
	preparedNativeScope = 0;
	worldCameraObservation = visibilityOfferCamera = {};
}

void DX12NativeScene::OnRuntimeDisabled()
{
	if (!runtime)
		return;
	ResetNativeFrameState();
	characterCasters.reset();
	loadingResetPending.store(false, std::memory_order_release);
	renderOwnerThread.store(0, std::memory_order_release);
	if (!nativeSessionStarted)
		return;
	nativeSessionStarted = false;
	runtime->shadows.Reset();
	runtime->acceleration.Stop();
	runtime->geometryCapture.Reset();
}

bool DX12NativeScene::CasterInTlas(RE::BSGeometry& geometry) const
{
	if (!runtime)
		return false;
	const auto scene = runtime->acceleration.GetScene();
	if (!scene || !scene->inputs || scene->scope != shadowLightScope.load(std::memory_order_acquire))
		return false;
	const auto* tri = geometry.AsTriShape();
	const auto& rt = geometry.GetGeometryRuntimeData();
	const bool illuminationMode = globals::features::dx12Control.ExecutesRaytracedIllumination();
	if (!tri || !rt.rendererData || rt.skinInstance || (rt.alphaProperty && !illuminationMode) || geometry.AsDynamicTriShape())
		return false;
	const auto counts = tri->GetTrishapeRuntimeData();
	auto desc = rt.vertexDesc;
	const DX12::CasterSource live{ reinterpret_cast<uintptr_t>(&geometry),
		DX12::CasterStreamIdentity(rt.rendererData->rawVertexData, rt.rendererData->vertexBuffer),
		DX12::CasterStreamIdentity(rt.rendererData->rawIndexData, rt.rendererData->indexBuffer),
		counts.vertexCount, uint32_t(counts.triangleCount) * 3u, desc.GetSize(), 0 };
	std::array<float, 12> transform{};
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			transform[4 * row + col] = geometry.world.rotate.entry[row][col] * geometry.world.scale;
	transform[3] = geometry.world.translate.x;
	transform[7] = geometry.world.translate.y;
	transform[11] = geometry.world.translate.z;
	const auto [begin, end] = scene->inputs->casterSources.equal_range(live.geometry);
	for (auto it = begin; it != end; ++it) {
		const auto& shape = scene->inputs->geometry[it->second];
		if ((shape->shadowCaster || (shape->illumination && illuminationMode)) &&
			DX12::SameCasterSource(shape->casterSource, live, shape->transform, transform))
			return true;
	}
	if (illuminationMode && characterCasters && globals::game::graphicsState) {
		const auto frame = globals::game::graphicsState->GetFrameCount();
		const auto moving = boundCurrent && boundCurrent->frame == frame ? boundCurrent->characters : characterCasters->Get(frame, scene->scope);
		if (moving && moving->scope == scene->scope) {
			for (const auto& [source, pose] : moving->auditedMovers)
				if (DX12::SameCasterSource(source, live, pose, transform))
					return true;
		}
	}
	return false;
}

void DX12NativeScene::AuditCasterCoverage(RE::BSGeometry& geometry) const
{
	if (!runtime)
		return;
	if (!coverageAudit.load(std::memory_order_relaxed) || !globals::state || !globals::state->IsDeveloperMode())
		return;
	(CasterInTlas(geometry) ? coveredCasterChecks : missingCasterChecks).fetch_add(1, std::memory_order_relaxed);
}

json DX12NativeScene::GetStatus() const
{
	if (!runtime)
		return { { "active", false } };
	json status = { { "active", globals::features::dx12Control.IsActive() },
		{ "mode", DX12Native::RendererModeName(globals::features::dx12Control.GetActiveMode()) },
		{ "clusters", NativeLLF::GetRenderer().GetClusterStatus() },
		{ "nativeFrameReady", IsNativeFrameReady() },
		{ "perLightVisibility", globals::features::dx12Control.UsesNativeLLF() && UsesPerLightVisibility() } };
	if (const auto failure = shadowBackendFailure.load(std::memory_order_acquire))
		status["backendFailure"] = *failure;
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
			{ "shaderWorkers", pool.helpers }, { "assistedTasks", pool.assistedTasks },
			{ "peakActive", pool.peakActive }, { "accepting", pool.accepting }, { "loading", pool.loading },
			{ "shaderCompiling", pool.shaderCompiling }, { "engineCpuFraction", pool.engineCpuFraction },
			{ "captureEmaUs", pool.captureEmaUs }, { "lanes", std::move(lanes) },
			{ "engineRequests", { { "pending", pool.engineRequests.pending }, { "submitted", pool.engineRequests.submitted },
									{ "coalesced", pool.engineRequests.coalesced }, { "rejected", pool.engineRequests.rejected },
									{ "consumed", pool.engineRequests.consumed }, { "canceled", pool.engineRequests.canceled } } } };
	}
	if (const auto grid = globals::features::dx12Resources().GetGrid()) {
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
				{ "placedMovers", tile->placedMovers ? tile->placedMovers->size() : 0u },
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
	if (const auto scene = runtime->acceleration.GetScene(); scene && scene->acceleration && scene->inputs) {
		status["tlas"] = { { "published", true }, { "scope", scene->scope }, { "revision", scene->geometryRevision },
			{ "instances", scene->inputs->InstanceCount() }, { "preparedShapes", scene->inputs->preparedShapes },
			{ "illuminationOnly", scene->inputs->illuminationOnly }, { "illuminationCutouts", scene->inputs->illuminationCutouts }, { "translucent", scene->inputs->translucent },
			{ "observedShapes", scene->inputs->observedShapes }, { "duplicateShapes", scene->inputs->duplicateShapes },
			{ "triangles", scene->inputs->triangles }, { "coverageView", WantsCoverage() },
			{ "movingVegetation", scene->inputs->movingVegetation }, { "uniqueBlas", scene->bottoms.size() },
			{ "blasBytes", scene->blasBytes }, { "tlasBytes", scene->tlasBytes },
			{ "pendingInstances", scene->inputs->pendingInstances } };
	} else {
		status["tlas"] = { { "published", false } };
	}
	status["casterCoverage"] = { { "coveredCasterChecks", coveredCasterChecks.load(std::memory_order_relaxed) },
		{ "missingCasterChecks", missingCasterChecks.load(std::memory_order_relaxed) } };
	if (globals::features::dx12Control.ExecutesRaytracedIllumination())
		status["reconstruction"] = { { "native", illumination.ReconstructionMask() }, { "fallback", illumination.FallbackMask() } };
	const auto& replacement = directLighting.Replacement();
	status["directLighting"] = { { "replacesShadowMaps", ReplacesShadowMaps() }, { "failed", directLighting.Failed() },
		{ "shadowMapDrawsSkipped", replacement.Skipped() }, { "shadowMapDrawsExecuted", replacement.Drawn() },
		{ "lastShadowMapDrawFrame", replacement.LastDrawnFrame() } };
	if (const auto lamps = glowingSurfaces.Get())
		status["directLighting"].update({ { "glowingSurfaces", lamps->size() }, { "movingGlowingSurfaces", std::ranges::count(*lamps, true, &DX12Native::GlowEmitter::moving) } });
	status["trace"] = { { "lastOutcome", magic_enum::enum_name(runtime->shadows.LastOutcome()) }, { "lights", runtime->shadows.LastLightCount() },
		{ "producedVisibilitySlices", runtime->shadows.LastLightCount() },
		{ "preset", "Raw" } };
	if (globals::game::graphicsState) {
		if (const auto mask = runtime->shadows.Get(globals::game::graphicsState->GetFrameCount())) {
			status["trace"]["secondaryWidth"] = mask->width;
			status["trace"]["secondaryHeight"] = mask->height;
		}
	}
	if (characterCasters) {
		const auto frame = globals::game::graphicsState ? globals::game::graphicsState->GetFrameCount() : UINT32_MAX;
		const auto casters = characterCasters->Get(frame, shadowLightScope.load(std::memory_order_acquire));
		status["characterCasters"] = { { "submitted", bool(casters) }, { "parts", casters ? casters->parts : 0u },
			{ "triangles", casters ? casters->triangles : 0u }, { "rigidInstances", casters ? casters->rigidInstances : 0u },
			{ "updateInterval", DX12::kCharacterUpdateInterval }, { "hasCutout", casters && casters->HasCutout() }, { "hasTranslucent", casters && casters->HasTranslucent() },
			{ "rejectedParts", characterCasters->RejectedParts() }, { "failure", characterCasters->Failure() } };
	}
	if (globals::features::dx12Control.UsesNativeLLF()) {
		if (const auto inventory = NativeLLF::Get().GetLatest()) {
			auto lightStatus = NativeLLF::InventoryStatus(*inventory);
			lightStatus["published"] = inventory->sources.size();
			lightStatus["shadowEligible"] = inventory->shadowLights.size();
			const auto policy = DX12Native::ExecutionPolicy(inventory->rtShadowsOverdrive);
			lightStatus["overdrive"] = inventory->rtShadowsOverdrive;
			lightStatus["staticReach"] = policy.reach;
			lightStatus["dynamicReach"] = policy.reach;
			lightStatus["proximityPercent"] = policy.proximityScale * 100.0f;
			lightStatus["authoredShadow"] = inventory->authoredShadowCount;
			lightStatus["inheritedShadow"] = inventory->inheritedShadowCount;
			lightStatus["countPromotedShadow"] = inventory->promotedShadowCount;
			lightStatus["overflow"] = inventory->overflowCount;
			lightStatus["invalidShadowProjection"] = inventory->invalidShadowProjectionCount;
			status["nativeLLF"] = std::move(lightStatus);
		}
	}
	return status;
}

void DX12NativeScene::CollectVisibility(bool drain)
{
	if (!backend || !nativeVisibilityConsumed.fence12)
		return;
	auto* fence = nativeVisibilityConsumed.fence12.get();
	const auto completed = fence->GetCompletedValue();
	for (auto& pending : retiringVisibility) {
		if (!pending.frame)
			continue;
		if (completed >= pending.consumed)
			pending.frame.reset();
		else if (drain)
			DX12Native::RetireAfterFences(std::move(pending.frame), backend->d3d12Device,
				{ DX12Native::FencePoint(fence, pending.consumed) });
	}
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
	if (held->receiverFence && SUCCEEDED(hr)) {
		CollectVisibility(false);
		for (auto& pending : retiringVisibility) {
			if (!pending.frame) {
				pending = { std::move(held), value };
				break;
			}
		}
	}
	if (held)
		DX12Native::RetireAfterFences(std::move(held), backend->d3d12Device,
			{ DX12Native::FencePoint(nativeVisibilityConsumed.fence12.get(), SUCCEEDED(hr) ? value : UINT64_MAX) });
	tracedInventoryRevision = 0;
	tracedMoverRevision = tracedActorRevision = 0;
}

bool DX12NativeScene::ReplacesShadowMaps() const
{
	return globals::game::graphicsState && directLighting.Replacement().Active(globals::game::graphicsState->GetFrameCount());
}

bool DX12NativeScene::SkipShadowMapDraw()
{
	return globals::game::graphicsState && directLighting.Replacement().Skip(globals::game::graphicsState->GetFrameCount());
}

void DX12NativeScene::BindTracedVisibilityCompute(ID3D11DeviceContext* context) const
{
	if (globals::game::graphicsState)
		directLighting.BindCompute(context, globals::game::graphicsState->GetFrameCount());
}

void DX12NativeScene::BindTracedVisibilityPixel(ID3D11DeviceContext* context) const
{
	if (globals::game::graphicsState)
		directLighting.BindPixel(context, globals::game::graphicsState->GetFrameCount());
}

void DX12NativeScene::TraceDirectLighting(uint32_t frame, bool worldConsumer)
{
	if (!globals::features::dx12Control.ExecutesRaytracedIllumination())
		return;
	if (rejectedCameraFrame == frame && frameIllumination.direct.shadows) {
		directLighting.CancelDelivery();
		directLighting.BindPixel(globals::d3d::context, frame);
		directLighting.BindCompute(globals::d3d::context, frame);
		return;
	}
	const auto& direct = frameIllumination.direct;
	const bool early = direct.enabled && direct.shadows && !UsesPerLightVisibility();
	if (early && !worldConsumer && (!boundCurrent || boundCurrent->frame != frame || directReceiverValue != boundCurrent->readyValue)) {
		directLighting.CancelDelivery();
		TracyPlot("DX12.Illumination.LateDirect", int64_t(1));
	}
	if (early && worldConsumer && backend && boundCurrent && boundCurrent->frame == frame &&
		attemptedReceiverValue != boundCurrent->readyValue) {
		attemptedReceiverValue = boundCurrent->readyValue;
		// Do not trigger synchronous shader compilation here. Let the first successful
		// composite warm the matching interior or exterior variant before handing off.
		const bool compositeReady = globals::deferred &&
		                            (Util::IsInterior() ? globals::deferred->mainCompositeInteriorCS.get() : globals::deferred->mainCompositeCS.get());
		const bool canOwnDirect = compositeReady && IlluminationDepth() && illumination.CanOwnDirect(*boundCurrent, frameIllumination);
		TracyPlot("DX12.Illumination.DirectHandoffReady", int64_t(canOwnDirect));
		if (directLighting.Submit(*backend, boundCurrent, direct, canOwnDirect)) {
			directReceiverValue = attemptedReceiverValue;
			TracyPlot("DX12.Illumination.LateDirect", int64_t(0));
		} else if (FAILED(backend->d3d11Context->Wait(boundCurrent->lightVisibilityFence.get(), boundCurrent->readyValue))) {
			RetireNativeVisibility();
		}
		TracyPlot("DX12.Illumination.DirectDelivered", int64_t(directReceiverValue == attemptedReceiverValue));
	}
	if (shareReceiver && direct.glowLamps && ReplacesShadowMaps()) {
		const auto scene = boundCurrent ? boundCurrent->scene : GetPublishedScene();
		const auto revision = characterCasters ? characterCasters->MoverRevision() : 0;
		if (scene && scene->inputs && scene->scope == shadowLightScope.load(std::memory_order_acquire) &&
			(glowFrame != frame || glowRevision != revision)) {
			glowFrame = frame;
			glowRevision = revision;
			glowingSurfaces.Update(scene->inputs, characterCasters ? characterCasters->GlowingMovers(frame, scene->scope) : std::vector<DX12Native::GlowingMover>{},
				scene->scope, frame);
		}
	}
	directLighting.Bind(frame);
}

bool DX12NativeScene::BindNativeVisibility(uint32_t frame, bool worldConsumer)
{
	BindShadowVisibility(frame, worldConsumer);
	TraceDirectLighting(frame, worldConsumer);
	if (!worldConsumer || !globals::features::dx12Control.ExecutesRaytracedIllumination() ||
		!frameIllumination.direct.enabled || !frameIllumination.direct.shadows || UsesPerLightVisibility())
		return true;
	if (rejectedCameraFrame == frame || directRetryFrame == frame || !runtime ||
		(boundCurrent && boundCurrent->frame == frame) || FreshWorldCameraObservation(frame))
		return true;
	directRetryFrame = frame;
	return false;
}

void DX12NativeScene::BindShadowVisibility(uint32_t frame, bool worldConsumer)
{
	if (!runtime)
		return;
	using namespace DX12Native;
	if (boundCurrent && boundCurrent->frame != frame)
		RetireNativeVisibility();
	if (!globals::features::dx12Control.UsesNativeLLF())
		return;
	if (!shareReceiver && !UsesPerLightVisibility()) {
		ID3D11ShaderResourceView* empty = nullptr;
		globals::d3d::context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &empty);
		return;
	}
	if (worldConsumer)
		RecordPublishedWorldCamera();
	// Only direct visibility needs to be bound before the first opaque material.
	const bool earlyReceiver = !UsesPerLightVisibility() && frameIllumination.direct.enabled && frameIllumination.direct.shadows;
	const bool receiverOnly = worldConsumer && shareReceiver && !earlyReceiver && runtime->shadows.ReceiverOnly(frame);
	DispatchNativeVisibility(worldConsumer && !receiverOnly);
	const bool invalidReceiver = [&] {
		if (!globals::features::dx12Control.ExecutesRaytracedIllumination())
			return false;
		if (rejectedCameraFrame == frame || !FreshWorldCameraObservation(frame))
			return true;
		const auto [width, height] = WorldRenderExtent();
		return !width || !height;
	}();
	if (invalidReceiver) {
		// A pre-publication caller may retry. Never publish an earlier camera to a final reader.
		if (boundCurrent && boundCurrent->frame == frame) {
			rejectedCameraFrame = frame;
			RetireNativeVisibility();
		}
		ID3D11ShaderResourceView* empty = nullptr;
		globals::d3d::context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &empty);
		return;
	}
#ifdef TRACY_ENABLE
	if (worldConsumer && consumerTimingFrame != frame) {
		consumerTimingFrame = frame;
		if (dispatchOfferFrame == frame) {
			const auto now = Util::GetQpcTicks();
			const auto frequency = Util::GetQpcFrequency();
			if (now > 0 && frequency > 0)
				TracyPlot("NativeLLF.dispatchOfferLeadMs", Util::QpcElapsedUs(dispatchOfferQpc, now, frequency) / 1000.0);
		}
	}
#endif
	// With no direct shadows the first reader is the opaque handoff, before deferred capture.
	if (worldConsumer && backend && shareReceiver && !earlyReceiver && runtime->shadows.ReceiverOnly(frame)) {
		ID3D11ShaderResourceView* empty = nullptr;
		backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &empty);
		return;
	}
	const bool illuminationMode = globals::features::dx12Control.ExecutesRaytracedIllumination();
	runtime->shadows.FinishPending(!illuminationMode || runtime->shadows.HasOffer(frame));
	if (!backend)
		return;
	const auto traced = runtime->shadows.Get(frame);
	const bool mask = UsesPerLightVisibility();
	const auto inventory = mask ? NativeLLF::Get().Get(frame) : nullptr;
	if (!traced || !traced->lightVisibilityFence || !traced->readyValue ||
		(mask ? !inventory || inventory->revision != tracedInventoryRevision ||
					(!traced->lightVisibility && !(traced->receiverFence && traced->receiverDepth &&
						inventory->shadowEmitters.empty() && !traced->dominantVisibility)) :
				!traced->receiverDepth)) {
		RetireNativeVisibility();
		return;
	}
	if (boundCurrent != traced) {
		std::optional<std::string> failure;
		try {
			if (!nativeVisibilityConsumed.fence11)
				nativeVisibilityConsumed.Create(backend->d3d12Device.get(), backend->d3d11Device.get(), "NativeLLF::VisibilityConsumed");
			const uint64_t completed = traced->lightVisibilityFence->GetCompletedValue();
			const bool directWait = worldConsumer && earlyReceiver && traced->receiverFence;
			TracyPlot("NativeLLF.visibilityQueueWait", int64_t(completed < traced->readyValue && !directWait));
			if (completed == UINT64_MAX)
				failure = "the D3D12 device was removed";
			else if (completed < traced->readyValue && !directWait) {
				if (const HRESULT hr = backend->d3d11Context->Wait(traced->lightVisibilityFence.get(), traced->readyValue); FAILED(hr))
					failure = std::format("fence wait returned 0x{:08X}", static_cast<uint32_t>(hr));
			}
		} catch (...) {
			try {
				failure = Util::DescribeCurrentD3DException();
			} catch (...) {
				return;
			}
		}
		if (failure) {
			if (!std::exchange(handOverFailureLogged, true))
				logger::warn("[DX12NativeScene] Traced shadows did not reach D3D11: {}", *failure);
			return;
		}
		handOverFailureLogged = false;
		boundCurrent = traced;
	}
	ID3D11ShaderResourceView* visibility = mask && (boundCurrent->visibilityLightCount || boundCurrent->dominantVisibility) ? boundCurrent->lightVisibility->srv : nullptr;
	backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &visibility);
}

uint32_t DX12NativeScene::NativeShadowSlot(uint32_t frame, uint32_t index, const NativeLLF::Frame* pinned) const
{
	if (!boundCurrent || boundCurrent->frame != frame)
		return DX12Native::kNoLightShadow;
	const auto owner = pinned ? std::shared_ptr<const NativeLLF::Frame>{} : NativeLLF::Get().Get(frame);
	const auto* inventory = pinned ? pinned : owner.get();
	if (!inventory || inventory->revision != tracedInventoryRevision || index >= inventory->raster.size())
		return DX12Native::kNoLightShadow;
	const uint32_t slot = inventory->raster[index].nativeShadow;
	return slot < boundCurrent->visibilityLightCount ? slot : DX12Native::kNoLightShadow;
}
