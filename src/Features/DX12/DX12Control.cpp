#include "DX12Control.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightingFeature.h"
#include "DX12NativeScene.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "State.h"
#include "Utils/DevBenchUx.h"
#include "Utils/UI.h"

bool DX12Control::HasAnyPendingRestart() const
{
	return globals::state && (!globals::state->IsFeatureDisabled("DX12") != UsesNativeLLF());
}

const char* DX12Control::GetSettingsLockReason(std::string_view feature) const
{
	return feature == "LightLimitFix" && UsesNativeLLF() ? T("menu.dx12.master.llf_replaced", "NativeLLF replaces Light Limit Fix for this session.") : nullptr;
}

void DX12Control::DrawUnloadedUI()
{
	DrawSimpleSettings();
	if (!failedLoadedMessage.empty())
		Feature::DrawUnloadedUI();
}

void DX12Control::DrawSimpleSettings()
{
	bool enabled = !globals::state->IsFeatureDisabled(GetShortName());
	if (ImGui::Checkbox(T("menu.dx12.master.enable", "Enable native DX12 features (restart required)"), &enabled))
		globals::state->SetFeatureBootEnabled(GetShortName(), enabled);
	if (HasAnyPendingRestart())
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "A game restart is required; DX12 Resources retains its boot state until then."));
	if (!IsActive())
		return;

	ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
	bool changed = ImGui::Checkbox(T("menu.dx12.budget.enabled", "Enable dynamic budgeting"), &settings.Budget.enabled);
	ImGui::BeginDisabled(!settings.Budget.enabled);
	changed |= ImGui::SliderInt(T("menu.dx12.budget.target_fps", "Target pre-FG FPS"), &settings.Budget.targetFps, 30, 165);
	ImGui::EndDisabled();
	if (changed)
		DX12::WorkloadBudget().Configure(settings.Budget);
	ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
	globals::features::dx12NativeScene.DrawSettings();
}

void DX12Control::DrawSettings()
{
	if (!IsActive()) {
		DrawSimpleSettings();
		return;
	}
	const bool developerMode = globals::state && globals::state->IsDeveloperMode();
	if (!Util::BeginPillTabBar("##DX12Tabs"))
		return;
	if (Util::BeginPillTabItem(T("menu.dx12.tab.stats", "Stats"))) {
		globals::features::dx12Resources.DrawResourceStatus();
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.tab.settings", "Settings"))) {
		DrawSimpleSettings();
		Util::EndPillTabItem();
	}
	if (IsActive() && developerMode && Util::BeginPillTabItem(T("menu.dx12.tab.dev", "Dev"))) {
		const auto budget = DX12::WorkloadBudget().Snapshot();
		ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
		ImGui::Text(T("menu.dx12.budget.fps_stats", "Pre-FG FPS %.1f / %d"), budget.fps, budget.settings.targetFps);
		ImGui::Text(T("menu.dx12.budget.stage_stats", "Workload stage %u / %u"), budget.stage, DX12::kMaximumWorkloadStage);
		ImGui::Text("Requested: %u | Applied pressure: %.2f", budget.requestedStage, budget.appliedPressure);
		ImGui::Text("Fast / slow frame time: %.2f / %.2f ms", budget.fastMs, budget.slowMs);
		ImGui::Text(T("menu.dx12.budget.skip_stats", "Skipped light updates %llu / rigid updates %llu"),
			static_cast<unsigned long long>(budget.skippedLights), static_cast<unsigned long long>(budget.skippedMovers));
		if (const auto inventory = NativeLLF::Get().GetLatest())
			ImGui::Text(T("menu.dx12.budget.admission_stats", "Visual lights %u admitted / %u excluded / %u eligible"),
				static_cast<unsigned>(inventory->sources.size()), inventory->adaptiveExcluded, inventory->adaptiveEligible);
		for (size_t i = 0; i < DX12::kEngineWorkCount; ++i) {
			const auto& work = budget.engineWork[i];
			ImGui::Text(T("menu.dx12.budget.engine_work_stats", "%s: %llu admitted / %llu skipped"),
				DX12::kEngineWorkNames[i], static_cast<unsigned long long>(work.admitted), static_cast<unsigned long long>(work.skipped));
		}
		if (budget.settings.enabled && budget.stage == DX12::kMaximumWorkloadStage && budget.fps < budget.settings.targetFps * 0.95)
			ImGui::TextDisabled("%s", T("menu.dx12.budget.minimum_fps", "Maximum workload reduction; target not reached."));
		ImGui::SeparatorText(T("menu.dx12.tab.resources", "Resources"));
		globals::features::dx12Resources.DrawSettings();
		globals::features::dx12Resources.DrawDevResourceStatus();
		globals::features::dx12NativeScene.DrawDevSettings();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

std::vector<std::pair<std::string_view, std::string_view>> DX12Control::GetShaderDefineOptions()
{
	return { { "NATIVE_LLF", "1" } };
}

void DX12Control::LoadSettings(json& input)
{
	const Settings defaults{};
	settings.Budget.enabled = input.value("DynamicBudget", defaults.Budget.enabled);
	settings.Budget.targetFps = std::clamp(input.value("TargetPreFGFPS", defaults.Budget.targetFps), 30, 165);
	if (globals::game::isVR) {
		loaded = false;
		return;
	}
	if (!loaded)
		return;
	auto native = input.value("NativeLLF", json::object());
	auto resources = input.value("Resources", json::object());
	auto scene = input.value("NativeScene", json::object());
	if (session.load(std::memory_order_acquire) == SessionState::Inactive)
		session.store(SessionState::Active, std::memory_order_release);
	if (!IsActive())
		return;
	DX12::WorkloadBudget().Configure(settings.Budget);
	globals::features::nativeLLF.LoadSettings(native);
	globals::features::dx12Resources.loaded = true;
	globals::features::dx12Resources.LoadSettings(resources);
	globals::features::dx12NativeScene.loaded = true;
	globals::features::dx12NativeScene.LoadSettings(scene);
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "DynamicBudget", settings.Budget.enabled },
		{ "TargetPreFGFPS", settings.Budget.targetFps } };
	globals::features::nativeLLF.SaveSettings(output["NativeLLF"]);
	globals::features::dx12Resources.SaveSettings(output["Resources"]);
	globals::features::dx12NativeScene.SaveSettings(output["NativeScene"]);
}

void DX12Control::RestoreDefaultSettings()
{
	json defaults = json::object();
	LoadSettings(defaults);
}

void DX12Control::OnRuntimeDisabled()
{
	auto expected = SessionState::Active;
	if (!session.compare_exchange_strong(expected, SessionState::Stopped, std::memory_order_acq_rel))
		return;
	NativeLLF::Get().Reset();
	globals::features::dx12NativeScene.OnRuntimeDisabled();
	globals::features::dx12Resources.OnRuntimeDisabled();
	DX12::ShutdownTaskScheduler();
}

void DX12Control::RegisterUxActions()
{
	if (!IsActive())
		return;
	FEATURE_QUERY("status", "Native shadow pipeline readiness, grid and published TLAS counts. Params: none.",
		[](const Feature*, const json&) -> json { return globals::features::dx12NativeScene.GetStatus(); });
	FEATURE_QUERY("inventory", "Returns the current native light inventory counts and frame. Params: none.",
		([](const Feature*, const json&) {
			const auto snapshot = NativeLLF::Get().GetLatest();
			if (!snapshot)
				return json::object();
			auto status = NativeLLF::InventoryStatus(*snapshot);
			status["lights"] = snapshot->sources.size();
			status["particles"] = snapshot->particleCount;
			status["backgroundGroupingPublications"] = snapshot->backgroundGroupingPublications;
			return status;
		}));
}

void DX12Control::PostPostLoad()
{
	if (!IsActive())
		return;
	globals::features::nativeLLF.PostPostLoad();
	globals::features::dx12NativeScene.PostPostLoad();
}

void DX12Control::DataLoaded()
{
	if (!IsActive())
		return;
	globals::features::nativeLLF.DataLoaded();
	globals::features::dx12Resources.DataLoaded();
}

void DX12Control::SetupResources()
{
	if (UsesNativeLLF())
		globals::features::nativeLLF.SetupResources();
}

void DX12Control::Prepass()
{
	if (UsesNativeLLF())
		globals::features::nativeLLF.Prepass();
}

void DX12Control::Reset()
{
	if (!UsesNativeLLF())
		return;
	globals::features::nativeLLF.Reset();
	if (IsActive())
		globals::features::dx12Resources.Reset();
}

void DX12Control::PreShadowMaps()
{
	if (!UsesNativeLLF())
		return;
	globals::features::nativeLLF.PreShadowMaps();
	if (IsActive()) {
		globals::features::dx12Resources.PreShadowMaps();
		globals::features::dx12NativeScene.PreShadowMaps();
	}
}

std::function<void()> DX12Control::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	return IsActive() ? globals::features::dx12NativeScene.OnRenderPassBegin(pass) : nullptr;
}

void DX12Control::OnOpaqueRasterReady()
{
	if (IsActive())
		globals::features::dx12NativeScene.OnOpaqueRasterReady();
}

void DX12Control::OnLoadingMenuEvent(bool opening)
{
	if (!IsActive())
		return;
	globals::features::dx12Resources.OnLoadingMenuEvent(opening);
	globals::features::dx12NativeScene.OnLoadingMenuEvent(opening);
}

void DX12Control::OnSceneTransitionReset(bool opening)
{
	if (!UsesNativeLLF())
		return;
	globals::features::nativeLLF.OnSceneTransitionReset(opening);
	if (IsActive()) {
		globals::features::dx12Resources.OnSceneTransitionReset(opening);
		globals::features::dx12NativeScene.OnSceneTransitionReset(opening);
	}
}

void DX12Control::DrawOverlay()
{
	if (IsActive())
		globals::features::dx12NativeScene.DrawOverlay();
}

bool DX12Control::IsOverlayVisible() const
{
	return IsActive() && globals::features::dx12NativeScene.IsOverlayVisible();
}
