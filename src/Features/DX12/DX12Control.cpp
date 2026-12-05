#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightingFeature.h"
#include "Globals.h"
#include "State.h"
#include "Utils/DevBenchUx.h"
#include "Utils/UI.h"

#include <algorithm>

void DX12Control::DrawSimpleSettings()
{
	ImGui::Checkbox(T("menu.dx12.master.enable", "Enable native DX12 features (restart required)"), &settings.Enabled);
	if (settings.Enabled != bootActive.load(std::memory_order_acquire))
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "A game restart is required; DX12 Resources retains its boot state until then."));
	if (!IsActive())
		return;

	int mode = IsOverdrive() ? 1 : 0;
	const char* modes[]{ T("menu.dx12.mode.offload", "DX12 Shadow Offload"), T("menu.dx12.mode.overdrive", "RT Shadows Overdrive") };
	if (ImGui::Combo(T("menu.dx12.mode.label", "Shadow mode"), &mode, modes, int(std::size(modes))))
		SetShadowMode(DX12Native::SanitizeShadowMode(uint32_t(mode)));
	ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
	globals::features::dx12NativeScene.DrawSettings();
	if (UsesNativeLLF() && globals::features::nativeLLF.loaded) {
		ImGui::SeparatorText(T("feature.native_llf.name", "Native LLF"));
		globals::features::nativeLLF.DrawSettings();
	}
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
		globals::features::dx12NativeScene.DrawDevSettings();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

void DX12Control::LoadSettings(json& input)
{
	const Settings defaults{};
	settings.Enabled = input.value("Enabled", defaults.Enabled);
	SetShadowMode(DX12Native::SanitizeShadowMode(input.value("ShadowMode", 1u)));
	if (!bootCaptured) {
		nativeLLFOwnership.store(settings.Enabled && !globals::game::isVR, std::memory_order_release);
		bootActive.store(settings.Enabled, std::memory_order_release);
		bootCaptured = true;
	}
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "Enabled", settings.Enabled }, { "ShadowMode", IsOverdrive() ? 1u : 0u } };
}

void DX12Control::RestoreDefaultSettings()
{
	json defaults = json::object();
	LoadSettings(defaults);
}

void DX12Control::SetShadowMode(DX12Native::ShadowMode mode)
{
	auto revision = shadowModeRevision.load(std::memory_order_relaxed);
	while (!shadowModeRevision.compare_exchange_weak(revision, DX12Native::NextShadowModeRevision(revision, mode),
		std::memory_order_acq_rel, std::memory_order_relaxed)) {}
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
