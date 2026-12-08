#include "Menu/MenuHotkeys.h"

#include "CSEditor/EditorWindow.h"
#include "Features/CSEditor.h"
#include "Features/PerformanceOverlay.h"
#include "Globals.h"
#include "Menu/HomePageRenderer.h"
#include "Menu/Presets/PresetExportPanel.h"
#include "Menu/PresetsPageRenderer.h"
#include "ShaderCache.h"

#include <algorithm>

std::span<const Menu::HotkeyBinding> Menu::HotkeyBindings()
{
	static constexpr HotkeyBinding bindings[] = {
		{ .key = "CSEditorToggleKey", .member = &Settings::CSEditorToggleKey, .capturing = &Menu::settingCSEditorToggleKey, .action = [](Menu&) {
			 auto* editorWindow = EditorWindow::GetSingleton();
			 if (!editorWindow)
				 return;
			 if (editorWindow->GetPreviewMode() == EditorWindow::PreviewMode::FreeCamera) {
				 editorWindow->ToggleFreeCameraLock();
			 } else if (editorWindow->IsInPreviewMode()) {
				 editorWindow->ExitPreviewMode();
			 } else {
				 CSEditor::ToggleEditorWindow();
			 }
		 },
			.previewMember = &Settings::ToggleKey },
		{ .key = "ToggleKey", .member = &Settings::ToggleKey, .capturing = &Menu::settingToggleKey, .action = [](Menu& menu) {
			 if (PresetExportPanel::IsOpen())
				 PresetsPageRenderer::DismissPopups();
			 if (!HomePageRenderer::ShouldShowFirstTimeSetup() && !EditorWindow::GetSingleton()->open) {
				 if (menu.IsEnabled) {
					 menu.Close();
				 } else {
					 menu.Open();
					 ImGui::GetIO().ClearInputKeys();  // Prevent toggle key from remaining "held" in ImGui after open.
				 }
			 } else if (HomePageRenderer::ShouldShowFirstTimeSetup()) {
				 HomePageRenderer::MarkFirstTimeSetupComplete();
			 }
		 },
			.legacyKey = "Toggle Key" },
		// Escape must reach ImGui for menu and dialog close.
		{ .key = "SkipCompilationKey", .member = &Settings::SkipCompilationKey, .capturing = &Menu::settingSkipCompilationKey, .action = [](Menu& menu) {
			 if (!menu.ShouldSwallowInput() && globals::shaderCache->IsCompiling())
				 globals::shaderCache->SetBackgroundCompilation(true);
		 },
			.legacyKey = "Skip Compilation Key",
			.swallowInImGui = false },
		{ .key = "EffectToggleKey", .member = &Settings::EffectToggleKey, .capturing = &Menu::settingsEffectsToggle, .action = [](Menu&) { globals::shaderCache->SetEnabled(!globals::shaderCache->IsEnabled()); }, .legacyKey = "Toggle Effects Key" },
		{ .key = "ShaderBlockPrevKey", .member = &Settings::ShaderBlockPrevKey, .capturing = &Menu::settingShaderBlockPrevKey, .action = [](Menu& menu) {
			 if (menu.settings.EnableShaderBlocking)
				 globals::shaderCache->IterateShaderBlock();
		 } },
		{ .key = "ShaderBlockNextKey", .member = &Settings::ShaderBlockNextKey, .capturing = &Menu::settingShaderBlockNextKey, .action = [](Menu& menu) {
			 if (menu.settings.EnableShaderBlocking)
				 globals::shaderCache->IterateShaderBlock(false);
		 } },
		{ .key = "OverlayToggleKey", .member = &Settings::OverlayToggleKey, .capturing = &Menu::settingOverlayToggleKey, .action = [](Menu&) {
			 auto& overlay = globals::features::performanceOverlay;
			 if (overlay.loaded)
				 overlay.SetShowInOverlay(!overlay.IsOverlayVisible());
		 } },
		{ .key = "ScreenshotKey", .member = &Settings::ScreenshotKey, .capturing = &Menu::settingScreenshotKey },
		{ .key = "Effects11ToggleKey", .member = &Settings::Effects11ToggleKey, .capturing = &Menu::settingEffects11ToggleKey },
		{ .key = "Effects11EditorKey", .member = &Settings::Effects11EditorKey, .capturing = &Menu::settingEffects11EditorKey, .consumesEscape = true },
	};
	static_assert([] {
		for (std::size_t i = 0; i < std::size(bindings); ++i)
			for (std::size_t j = i + 1; j < std::size(bindings); ++j)
				if (std::string_view(bindings[i].key) == bindings[j].key)
					return false;
		return true;
	}());
	return bindings;
}

void Menu::BindHotkeyAction(std::string_view a_key, std::function<void()> a_action)
{
	if (std::ranges::none_of(HotkeyBindings(), [a_key](const HotkeyBinding& binding) { return a_key == binding.key; })) {
		logger::warn("Ignoring an action for unknown hotkey {}", a_key);
		return;
	}
	std::scoped_lock lock(hotkeyHandlersMutex);
	hotkeyHandlers.insert_or_assign(std::string(a_key), std::move(a_action));
}

bool Menu::RunHotkeyAction(const HotkeyBinding& a_binding)
{
	if (a_binding.action) {
		a_binding.action(*this);
		return true;
	}
	std::function<void()> handler;
	{
		std::scoped_lock lock(hotkeyHandlersMutex);
		if (const auto it = hotkeyHandlers.find(a_binding.key); it != hotkeyHandlers.end())
			handler = it->second;
	}
	if (!handler)
		return false;
	handler();
	return true;
}
