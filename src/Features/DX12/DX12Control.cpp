#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "DX12Resources.h"
#include "Features/NativeLLF/NativeLLF.h"
#include "Globals.h"
#include "State.h"
#include "Utils/DevBenchUx.h"
#include "Utils/UI.h"

#include <algorithm>

DX12::ControlMode DX12Control::GetMode() const
{
	return DX12::ControlMode::Overdrive;
}

void DX12Control::PostPostLoad()
{
	if (UsesNativeLLF())
		NativeLLF::InstallEngineLightHooks();
}

void DX12Control::Reset()
{
	if (UsesNativeLLF())
		NativeLLF::Get().AdvanceParticleInput();
}

void DX12Control::OnSceneTransitionReset(bool opening)
{
	if (opening && UsesNativeLLF())
		NativeLLF::Get().Reset();
}

void DX12Control::DrawSimpleSettings()
{
	const char* modes[]{ T("menu.dx12.mode.overdrive", "DX12 Shadows") };
	int index = 0;
	ImGui::Combo(T("menu.dx12.mode.label", "Mode"), &index, modes, int(std::size(modes)));
	ImGui::Checkbox(T("menu.dx12.master.enable", "Enable native DX12 features (restart required)"), &settings.Enabled);
	if (settings.Enabled != bootActive.load(std::memory_order_acquire))
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "A game restart is required; DX12 Resources retains its boot state until then."));
	if (!IsActive())
		return;

	ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
	globals::features::dx12NativeScene.DrawSettings();
	ImGui::SeparatorText(T("menu.dx12.tab.resources", "Resources"));
	globals::features::dx12Resources.DrawSettings();
}

void DX12Control::DrawSettings()
{
	const bool developerMode = globals::state && globals::state->IsDeveloperMode();
	if (!Util::BeginPillTabBar("##DX12Tabs"))
		return;
	if (Util::BeginPillTabItem(T("menu.dx12.tab.resources", "Resources"))) {
		if (IsActive())
			globals::features::dx12Resources.DrawResourceStatus();
		else
			ImGui::TextDisabled("%s", T("menu.dx12.resources.inactive", "DX12 Resources is inactive."));
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.tab.settings", "Settings"))) {
		DrawSimpleSettings();
		Util::EndPillTabItem();
	}
	if (IsActive() && developerMode && Util::BeginPillTabItem(T("menu.dx12.tab.dev", "Dev"))) {
		globals::features::dx12Resources.DrawDevResourceStatus();
		if (!UsesNativeLLF()) globals::features::dx12NativeScene.DrawDevSettings();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

void DX12Control::LoadSettings(json& input)
{
	const Settings defaults{};
	settings.Enabled = input.value("Enabled", defaults.Enabled);
	settings.Mode = static_cast<int>(DX12::ControlMode::Overdrive);
	if (!bootCaptured) {
		nativeLLFOwnership.store(settings.Enabled && !globals::game::isVR, std::memory_order_release);
		bootActive.store(settings.Enabled, std::memory_order_release);
		bootCaptured = true;
	}
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "Enabled", settings.Enabled }, { "Mode", settings.Mode } };
}

void DX12Control::RestoreDefaultSettings()
{
	settings = {};
}

void DX12Control::OnRuntimeDisabled()
{
	if (!bootActive.exchange(false, std::memory_order_acq_rel))
		return;
	globals::features::dx12NativeScene.OnRuntimeDisabled();
	globals::features::dx12Resources.OnRuntimeDisabled();
}

