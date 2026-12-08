#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "../NativeLLF/NativeLLF.h"
#include "Globals.h"
#include "State.h"
#include "Utils/UI.h"

void DX12Control::DrawSimpleSettings()
{
	ImGui::Checkbox(T("menu.dx12.master.enable", "Enable native DX12 features (restart required)"), &settings.Enabled);
	if (settings.Enabled != bootActive.load(std::memory_order_acquire))
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "A game restart is required; DX12 Resources retains its boot state until then."));
	if (!IsActive())
		return;

	ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
	bool changed = ImGui::Checkbox(T("menu.dx12.budget.enabled", "Enable dynamic budgeting"), &settings.Budget.enabled);
	ImGui::BeginDisabled(!settings.Budget.enabled);
	changed |= ImGui::SliderFloat(T("menu.dx12.budget.cpu", "CPU target (ms)"), &settings.Budget.cpuMs, 0.5f, 10.0f, "%.1f");
	changed |= ImGui::SliderFloat(T("menu.dx12.budget.gpu", "GPU target (ms)"), &settings.Budget.gpuMs, 0.5f, 15.0f, "%.1f");
	ImGui::EndDisabled();
	if (changed)
		DX12::WorkloadBudget().Configure(settings.Budget);
	ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
	globals::features::dx12NativeScene.DrawSettings();
}

void DX12Control::DrawSettings()
{
	const bool developerMode = globals::state && globals::state->IsDeveloperMode();
	if (!Util::BeginPillTabBar("##DX12Tabs"))
		return;
	if (Util::BeginPillTabItem(T("menu.dx12.tab.stats", "Stats"))) {
		if (IsActive()) {
			const auto budget = DX12::WorkloadBudget().Snapshot();
			ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
			ImGui::Text(T("menu.dx12.budget.cpu_stats", "CPU capture %.2f ms / worker elapsed %.2f ms"), budget.captureMs, budget.workerMs);
			ImGui::Text(T("menu.dx12.budget.gpu_stats", "GPU busiest sampled queue %.2f ms / shadow %.2f ms"), budget.gpuMs, budget.shadowMs);
			ImGui::Text(T("menu.dx12.budget.scale_stats", "CPU admission %.0f%% / GPU admission %.0f%%"), budget.cpuScale * 100.0, budget.gpuScale * 100.0);
			if (budget.settings.enabled && budget.gpuSampled && budget.shadowMs > budget.settings.gpuMs)
				ImGui::TextDisabled("%s", T("menu.dx12.budget.minimum_gpu", "Mandatory shadow work exceeds target."));
			globals::features::dx12Resources.DrawResourceStatus();
		}
		else
			ImGui::TextDisabled("%s", T("menu.dx12.resources.inactive", "DX12 Resources is inactive."));
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.tab.settings", "Settings"))) {
		DrawSimpleSettings();
		Util::EndPillTabItem();
	}
	if (IsActive() && developerMode && Util::BeginPillTabItem(T("menu.dx12.tab.dev", "Dev"))) {
		ImGui::SeparatorText(T("menu.dx12.tab.resources", "Resources"));
		globals::features::dx12Resources.DrawSettings();
		globals::features::dx12Resources.DrawDevResourceStatus();
		globals::features::dx12NativeScene.DrawDevSettings();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

void DX12Control::LoadSettings(json& input)
{
	const Settings defaults{};
	settings.Enabled = input.value("Enabled", defaults.Enabled);
	settings.Budget.enabled = input.value("DynamicBudget", defaults.Budget.enabled);
	settings.Budget.cpuMs = DX12::ValidBudget(input.value("CpuBudgetMs", defaults.Budget.cpuMs), defaults.Budget.cpuMs, 10.0f);
	settings.Budget.gpuMs = DX12::ValidBudget(input.value("GpuBudgetMs", defaults.Budget.gpuMs), defaults.Budget.gpuMs, 15.0f);
	DX12::WorkloadBudget().Configure(settings.Budget);
	if (!bootCaptured) {
		nativeLLFOwnership.store(settings.Enabled && !globals::game::isVR, std::memory_order_release);
		bootActive.store(settings.Enabled, std::memory_order_release);
		bootCaptured = true;
	}
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "Enabled", settings.Enabled }, { "DynamicBudget", settings.Budget.enabled },
		{ "CpuBudgetMs", settings.Budget.cpuMs }, { "GpuBudgetMs", settings.Budget.gpuMs } };
}

void DX12Control::RestoreDefaultSettings()
{
	json defaults = json::object();
	LoadSettings(defaults);
}

void DX12Control::OnRuntimeDisabled()
{
	if (!bootActive.exchange(false, std::memory_order_acq_rel))
		return;
	NativeLLF::Get().Reset();
	globals::features::dx12NativeScene.OnRuntimeDisabled();
	globals::features::dx12Resources.OnRuntimeDisabled();
	DX12::ShutdownTaskScheduler();
}
