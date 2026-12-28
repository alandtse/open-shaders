#include "OverlayRenderer.h"
#include "BackgroundBlur.h"
#include "HomePageRenderer.h"
#include "ThemeManager.h"

#include <array>
#include <cmath>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_internal.h>
#include <winrt/base.h>

#include "CSEditor/EditorWindow.h"
#include "Feature.h"
#include "FeatureIssues.h"
#include "Features/DX12/DX12Control.h"
#include "Features/DX12/NativePipelineStartup.h"
#include "Features/Effects11/Editor/Effects11Editor.h"
#include "Features/Effects11/EffectManager.h"
#include "Features/HDRDisplay.h"
#include "Features/RenderDoc.h"
#include "Features/SceneSelector.h"
#include "Features/Upscaling.h"
#include "Features/VR.h"
#include "Globals.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/CursorLoader.h"
#include "Menu/DesktopMirrorDrawData.h"
#include "Menu/FontAtlasState.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/Presets/PresetExportPanel.h"
#include "Menu/PresetsPageRenderer.h"
#include "Menu/SettingsTabRenderer.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/ImGuiLayout.h"
#include "Utils/UISurface.h"

#include "Features/PerformanceOverlay.h"
#include "Features/PerformanceOverlay/ABTesting/ABTesting.h"

namespace
{
	DesktopMirrorDrawData pendingDesktopMirror;
	ImDrawData* pendingDesktopMirrorSource = nullptr;

	/** @brief Standalone (feature) shader compiles, sampled once per frame by TrackFeatureShaderBatch. */
	uint32_t s_featureShadersPending = 0;
	/** @brief Largest pending count since the queue last drained; the cache only tracks what is left. */
	uint32_t s_featureShaderBatchSize = 0;

	/** @brief Samples the standalone compile queue; must run every frame so a drained queue resets the batch. */
	void TrackFeatureShaderBatch()
	{
		s_featureShadersPending = globals::shaderCache->GetStandalonePending();
		s_featureShaderBatchSize = s_featureShadersPending ? (std::max)(s_featureShaderBatchSize, s_featureShadersPending) : 0;
	}

	/** @brief Draws shader compilation progress with a centered label. */
	void DrawShaderProgressBar(float percent, float barWidth, const char* overlay)
	{
		const auto& style = ImGui::GetStyle();
		const float width = std::max(1.0f, barWidth > 0.0f ? barWidth : ImGui::CalcItemWidth());
		const float height = ImGui::GetFrameHeight();
		ImGui::Dummy(ImVec2(width, height));
		const ImVec2 bbMin = ImGui::GetItemRectMin();
		const ImVec2 bbMax = ImGui::GetItemRectMax();
		auto* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled(bbMin, bbMax, ImGui::GetColorU32(ImGuiCol_FrameBg), style.FrameRounding);

		Util::ImGuiLayout::DrawProgressFill(drawList, ImRect(bbMin, bbMax), percent,
			ImGui::GetColorU32(ImGuiCol_PlotHistogram), style.FrameRounding);

		const ImVec2 textSize = ImGui::CalcTextSize(overlay);
		const ImVec2 textPos(bbMin.x + std::max(style.FramePadding.x, (width - textSize.x) * 0.5f),
			bbMin.y + std::max(0.0f, (height - textSize.y) * 0.5f));
		drawList->PushClipRect(bbMin, bbMax, true);
		drawList->AddText(textPos, ImGui::GetColorU32(ImGuiCol_Text), overlay);
		drawList->PopClipRect();
	}

	/** @brief Progress of the current standalone compile batch. */
	void DrawFeatureShaderProgress(bool compiling, float barWidth = 0.0f)
	{
		const uint32_t completed = s_featureShaderBatchSize - s_featureShadersPending;
		const float percent = static_cast<float>(completed) / static_cast<float>(s_featureShaderBatchSize);
		const auto progressOverlay = fmt::format("{}/{} ({:2.1f}%)", completed, s_featureShaderBatchSize, 100 * percent);
		const char* title = compiling ?
		                        T("overlay.compiling_feature_shaders", "Compiling Feature Shaders") :
		                        T("overlay.loading_feature_shaders", "Loading Feature Shaders");
		const char* hint = T("overlay.feature_shaders_pending", "Some effects (e.g. Physical Sky) stay inactive until this finishes.");
		const float width = std::max(1.0f, barWidth > 0.0f ? barWidth : ImGui::CalcItemWidth());
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
		ImGui::TextUnformatted(title);
		DrawShaderProgressBar(percent, width, progressOverlay.c_str());
		ImGui::TextUnformatted(hint);
		ImGui::PopTextWrapPos();
	}

	bool IsMenuBackgroundHidden()
	{
		const auto* menu = Menu::GetSingleton();
		return !EditorWindow::GetSingleton()->open &&
		       (menu->IsEnabled || menu->openFade > 0.0f || globals::features::vr.HelperRequestsRender()) && !menu->IsBackgroundVisible();
	}

	bool IsSupportedDesktopMirrorFormat(const DXGI_FORMAT format)
	{
		return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
		       format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	}

	/**
	 * @brief Begins an auto-sized status window on the themed OverlayCard surface, kept behind the main menu.
	 * @param name ImGui window name.
	 * @param position Screen position of the pivot point.
	 * @param pivot Window anchor: (0, 0) is its top-left corner, (1, 0) its top-right.
	 * @param padding Window padding in pixels, already scaled.
	 * @return False when the window is collapsed or clipped; EndOverlaySurface must still be called.
	 */
	bool BeginOverlaySurface(const char* name, const ImVec2& position, const ImVec2& pivot, const ImVec2& padding, ImGuiWindowFlags extraFlags = 0)
	{
		using Constants = ThemeManager::Constants;
		ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
		ImGui::SetNextWindowBgAlpha(0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ImGui::GetStyle().FrameRounding * Constants::TOAST_ROUNDING_SCALE);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
		const bool visible = ImGui::Begin(name, nullptr,
			ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | extraFlags);
		if (auto* menuWindow = ImGui::FindWindowByID(ImHashStr("###CommunityShaders")); menuWindow && menuWindow->WasActive)
			ImGui::BringWindowToDisplayBehind(ImGui::GetCurrentWindow(), menuWindow);
		if (visible) {
			Util::Surface::Options surface;
			surface.rounding = ImGui::GetStyle().WindowRounding;
			const ImVec2 windowPos = ImGui::GetWindowPos();
			const ImVec2 size = ImGui::GetWindowSize();
			Util::Surface::Draw(ImGui::GetWindowDrawList(), windowPos, ImVec2(windowPos.x + size.x, windowPos.y + size.y), Util::Surface::Role::OverlayCard, surface);
		}
		return visible;
	}

	/** @brief Ends the window begun by BeginOverlaySurface. */
	void EndOverlaySurface()
	{
		ImGui::End();
		ImGui::PopStyleVar(3);
	}

	bool BeginShaderStatusCard(const ImVec2& cardPosition)
	{
		using Constants = ThemeManager::Constants;
		const float scale = Util::GetUIScale();
		return BeginOverlaySurface("ShaderCompilationInfo", cardPosition, ImVec2(0.0f, 0.0f),
			ImVec2(Constants::TOAST_PADDING_X * scale, Constants::TOAST_PADDING_Y * scale));
	}

	void EndShaderStatusCard(const ImVec4& accentColor)
	{
		using Constants = ThemeManager::Constants;
		const float scale = Util::GetUIScale();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 p0 = ImGui::GetWindowPos();
		const ImVec2 size = ImGui::GetWindowSize();
		const ImVec2 p1(p0.x + size.x, p0.y + size.y);
		const float rounding = ImGui::GetStyle().WindowRounding;
		const ImU32 accent = ImGui::ColorConvertFloat4ToU32(ImVec4(accentColor.x, accentColor.y, accentColor.z, Constants::TOAST_ACCENT_ALPHA));
		Util::Surface::DrawAccentFrame(draw, p0, p1, accent, rounding, Constants::TOAST_BORDER_THICKNESS * scale, 0.0f);
		EndOverlaySurface();
	}

	/** @brief One-line chip in the top-right corner, shown while RenderDoc is attached and its overlay is not hidden. */
	void DrawRenderDocChip()
	{
		if (!RenderDoc::GetSingleton()->ShouldShowOverlay())
			return;

		using Constants = ThemeManager::Constants;
		const float scale = Util::GetUIScale();
		const float margin = Constants::OVERLAY_WINDOW_POSITION * scale;
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const ImVec2 topRight(viewport->WorkPos.x + viewport->WorkSize.x - margin, viewport->WorkPos.y + margin);
		const ImVec2 padding(Constants::OVERLAY_CHIP_PADDING_X * scale, Constants::OVERLAY_CHIP_PADDING_Y * scale);

		if (BeginOverlaySurface("RenderDocInfo", topRight, ImVec2(1.0f, 0.0f), padding,
				ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing)) {
			const float gap = Constants::ICON_LABEL_GAP * scale;
			ImGui::PushStyleColor(ImGuiCol_Text, Menu::GetSingleton()->GetTheme().StatusPalette.Warning);
			Icons::Text(Icons::TI(ICON_TI_APERTURE));
			ImGui::PopStyleColor();
			ImGui::SameLine(0.0f, gap);
			ImGui::TextUnformatted(T("feature.developer_tools.renderdoc", "RenderDoc"));
			ImGui::SameLine(0.0f, gap);
			ImGui::TextDisabled("%s", T("overlay.renderdoc_capture_hint", "F12 to capture"));
		}
		EndOverlaySurface();
	}

	void DrawShaderCompilationFailures(uint64_t failed, const Menu::ThemeSettings& themeSettings)
	{
		if (failed) {
			ImGui::TextColored(themeSettings.StatusPalette.Error,
				T("overlay.shaders_failed", "ERROR: %llu shaders failed to compile. Check installation and OpenShaders.log"),
				static_cast<unsigned long long>(failed));

			if (FeatureIssues::HasPotentialShaderModifyingFeatures()) {
				ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", T("overlay.modified_features", "Features that may have modified shaders detected. Check Feature Issues in the Menu."));
			}
		}
	}

	void DrawEffects11Errors(const Menu::ThemeSettings& themeSettings)
	{
		auto& effectManager = EffectManager::GetSingleton();
		if (!effectManager.IsInitialized())
			return;

		uint32_t effectFailed = effectManager.GetFailedEffectCount();
		if (effectFailed) {
			ImGui::TextColored(themeSettings.StatusPalette.Error, "%s",
				I18n::GetSingleton()->Format("overlay.effects_failed", { { "count", std::to_string(effectFailed) } },
										"ERROR: {count} effect(s) failed to compile")
					.c_str());
			for (const auto& err : effectManager.GetAllErrors())
				ImGui::TextColored(themeSettings.StatusPalette.Error, "  %s", err.c_str());
		}
	}

}  // namespace

void OverlayRenderer::RenderOverlay(
	Menu& menu,
	const std::function<void()>& processInputEventQueue,
	const std::function<void()>& drawSettings,
	const std::function<const char*(std::vector<InputCombo>)>& keyIdToString,
	float& cachedFontSize,
	float currentFontSize)
{
	BackgroundBlur::RestoreRetainedBuffers();

	// Apply the VR panel size before pumping input: PumpInput reads
	// io.DisplaySize to map wand UV to pixels for this frame.
	ApplyVRPanelDisplaySize();
	// Always sync, including frames that skip drawing, so closing the last CS UI restores vanity.
	menu.SyncVanityCamera();

	processInputEventQueue();

	auto& io = ImGui::GetIO();
	const bool acceptsInput = !menu.IsPreviewFlying() &&
	                          (menu.ShouldSwallowInput() || globals::features::vr.HelperRequestsRender());
	io.SetAppAcceptingEvents(acceptsInput);
	if (!acceptsInput) {
		io.ClearEventsQueue();
		io.ClearInputKeys();
		io.ClearInputMouse();
		io.WantSetMousePos = false;
		ImGui::ClearActiveID();
	}

	// Before the skip check so the editor's close edge is never missed.
	auto* editorWindow = EditorWindow::GetSingleton();
	if (editorWindow->open && !EditorWindow::CanBeOpen())
		editorWindow->open = false;
	editorWindow->UpdateOpenState();
	menu.UpdateOpenFade(io.DeltaTime);
	TrackFeatureShaderBatch();

	if (ShouldSkipRendering()) {
		Util::CursorLoader::ReleaseNativeCursor();
		EditorWindow::GetSingleton()->FinishGameHourSliderFrame(false);
		io.ClearInputKeys();
		io.ClearEventsQueue();
		EditorWindow::GetSingleton()->UpdateOpenState();
		return;
	}

	HandleFontReload(menu, cachedFontSize, currentFontSize);
	InitializeImGuiFrame(menu);

	RenderShaderCompilationStatus(keyIdToString);
	RenderShaderBlockingStatus();
	DrawRenderDocChip();

	auto& effects11Editor = Effects11Editor::GetSingleton();
	if (effects11Editor.IsOpen() && menu.IsOpen())
		effects11Editor.Close(false);
	if (editorWindow->open) {
		bool flying = editorWindow->IsPreviewFlying();
		io.MouseDrawCursor = !flying;
		if (flying)
			io.MousePos = { -FLT_MAX, -FLT_MAX };  // prevent hover/tooltips during active flying
		const auto& context = *ImGui::GetCurrentContext();
		const bool editedBefore = context.ActiveIdHasBeenEditedThisFrame;
		editorWindow->Draw();
		SettingsTabRenderer::CheckThemeChanged((!editedBefore && context.ActiveIdHasBeenEditedThisFrame) ||
											   ImGui::IsMouseReleased(ImGuiMouseButton_Left) || context.NavActivateId != 0);
	} else if (effects11Editor.IsOpen()) {
		io.MouseDrawCursor = true;
		effects11Editor.Draw();
	} else if (menu.IsEnabled || menu.openFade > 0.0f || HomePageRenderer::ShouldShowFirstTimeSetup() ||
			   globals::features::vr.HelperRequestsRender()) {
		ImGui::GetIO().MouseDrawCursor = menu.IsEnabled || HomePageRenderer::ShouldShowFirstTimeSetup() || globals::features::vr.HelperRequestsRender();
		// Helper-requested render: the helper's in-scene focus model routed
		// focus here. Draw the settings UI even though Menu::IsEnabled hasn't
		// been flipped by the local TAB hotkey. This honors the
		// kClientFlag_RendersOnFocus contract we advertised at registration.
		if (menu.IsEnabled || menu.openFade > 0.0f || globals::features::vr.HelperRequestsRender()) {
			const auto& context = *ImGui::GetCurrentContext();
			const bool editedBefore = context.ActiveIdHasBeenEditedThisFrame;
			drawSettings();
			// Only frames that edited something pay for the check; search boxes edit too, so it compares.
			const bool edited = !editedBefore && context.ActiveIdHasBeenEditedThisFrame;
			if (edited)
				globals::state->CheckCoreSettingsChanged();
			SettingsTabRenderer::CheckThemeChanged(edited || ImGui::IsMouseReleased(ImGuiMouseButton_Left) || context.NavActivateId != 0);
		}
	} else {
		ImGui::GetIO().MouseDrawCursor = PresetExportPanel::IsOpen();
	}

	// Enabling a Baseline pack can happen from either the menu or the CS editor, and the answer outlives the page.
	if (editorWindow->open || menu.IsOpen())
		UnifiedPresetCatalog::GetSingleton().DrawBaselineOverlapPrompt();

	// The editor draws its own notifications; while it is closed they still need a host, e.g. the
	// "cannot open in a loading screen" warning raised by the toggle hotkey.
	if (!editorWindow->open)
		Util::Notifications::Draw();

	PresetsPageRenderer::DrawPopups();
	RenderFeatureOverlays();
	RenderFirstTimeSetupOverlay();
	HandleABTesting();
	editorWindow->FinishGameHourSliderFrame(true);
	editorWindow->undoHistory.EndFrame(ImGui::GetFrameCount(), Util::InteractionEndedThisFrame());
	FinalizeImGuiFrame();
}

bool OverlayRenderer::ShouldSkipRendering()
{
	if (Effects11Editor::GetSingleton().IsOpen())
		return false;
	auto shaderCache = globals::shaderCache;
	auto failed = shaderCache->GetCurrentFailedCount();
	auto hide = shaderCache->IsHideErrors();
	auto* abTestingManager = ABTestingManager::GetSingleton();
	auto* renderDoc = RenderDoc::GetSingleton();

	uint32_t effectFailed = EffectManager::GetSingleton().IsInitialized() ? EffectManager::GetSingleton().GetFailedEffectCount() : 0;

	const auto native = DX12Native::Startup::GetProgress();
	return !(shaderCache->IsCompiling() || native.compiling || (native.failed && !hide) ||
			 s_featureShadersPending ||
			 Menu::GetSingleton()->IsOpen() ||
			 Menu::GetSingleton()->openFade > 0.0f ||
			 HomePageRenderer::ShouldShowFirstTimeSetup() ||
			 EditorWindow::GetSingleton()->open ||
			 Util::Notifications::HasAny() ||
			 PresetExportPanel::IsOpen() ||
			 abTestingManager->IsEnabled() ||
			 (failed && !hide) ||
			 effectFailed ||
			 globals::features::performanceOverlay.IsOverlayVisible() ||
			 globals::features::sceneSelector.IsOverlayVisible() ||
			 (globals::features::dx12Control.loaded && globals::features::dx12Control.IsOverlayVisible()) ||
			 renderDoc->ShouldShowOverlay() ||
			 globals::features::vr.HelperRequestsRender());
}

void OverlayRenderer::HandleFontReload(Menu& menu, float& cachedFontSize, float currentFontSize)
{
	bool fontSizeChanged = std::abs(cachedFontSize - currentFontSize) > ThemeManager::Constants::FONT_CACHE_EPSILON;
	std::string desiredSignature = menu.BuildFontSignature(currentFontSize);
	bool signatureChanged = desiredSignature != MenuFonts::GetAtlasState().cachedFontSignature;

	if (fontSizeChanged || signatureChanged) {
		if (!ThemeManager::ReloadFont(menu, cachedFontSize)) {
			logger::warn("OverlayRenderer::HandleFontReload() - Font reload failed");
		}
	}
}

bool OverlayRenderer::ApplyVRPanelDisplaySize()
{
	uint32_t panelW = 0, panelH = 0;
	if (!globals::game::isVR || !globals::features::vr.GetHelperPanelSize(panelW, panelH))
		return false;

	// VR: canvas must equal the helper panel's pixel size 1:1, or wand
	// clicks (mapped via the same DisplaySize-based UV) drift from the
	// resized content. The desktop mirror shares this size and can clip on
	// a differing swapchain resolution; pre-existing, not a regression.
	auto& io = ImGui::GetIO();
	io.DisplaySize = ImVec2(static_cast<float>(panelW), static_cast<float>(panelH));
	io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
	return true;
}

void OverlayRenderer::InitializeImGuiFrame(Menu& menu)
{
	// Start the Dear ImGui frame
	ImGui_ImplDX11_NewFrame();
	ImGui_ImplWin32_NewFrame();

	// ImGui_ImplWin32_NewFrame() above overwrites DisplaySize from the window
	// rect, so the panel size must be re-applied here before ImGui::NewFrame.
	const bool vrPanel = ApplyVRPanelDisplaySize();
	if (!vrPanel) {
		DXGI_SWAP_CHAIN_DESC desc{};
		globals::d3d::swapChain->GetDesc(&desc);
		const float displayW = static_cast<float>(desc.BufferDesc.Width);
		const float displayH = static_cast<float>(desc.BufferDesc.Height);
		Util::UpdateImGuiInput(desc.OutputWindow, displayW, displayH);
	}
	// The wand drives the cursor in VR (PumpInput), so skip the desktop
	// cursor injection above for the panel case, since it would fight the wand position.

	ImGui::NewFrame();

	// Detect display size change to reset window layout. The VR canvas size
	// is not invariant (it tracks panel resolution/supersampling), which is
	// exactly the kind of change this catches.
	const float2 currentDisplaySize{ ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y };
	if (menu.lastDisplaySize.x > 0.f && menu.lastDisplaySize != currentDisplaySize) {
		logger::info("Display size changed: {}x{} -> {}x{}, resetting window layout",
			menu.lastDisplaySize.x, menu.lastDisplaySize.y, currentDisplaySize.x, currentDisplaySize.y);
		menu.resetLayout = true;
		EditorWindow::GetSingleton()->resetLayout = true;
		Effects11Editor::GetSingleton().RequestLayoutReset();
		globals::features::performanceOverlay.ResetWindowLayout();
		globals::features::sceneSelector.ResetWindowLayout();
	}
	menu.lastDisplaySize = currentDisplaySize;

	ThemeManager::SetupImGuiStyle(menu);
}

void OverlayRenderer::RenderShaderCompilationStatus(const std::function<const char*(std::vector<InputCombo>)>& keyIdToString)
{
	auto shaderCache = globals::shaderCache;
	auto failed = shaderCache->GetCurrentFailedCount();
	auto hide = shaderCache->IsHideErrors();

	const float scale = Util::GetUIScale();
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * scale;

	const auto native = DX12Native::Startup::GetProgress();
	const auto progress = shaderCache->GetTaskProgress();
	const uint64_t totalShaders = progress.total;
	const uint64_t compiledShaders = progress.successful;

	auto state = globals::state;
	auto& themeSettings = Menu::GetSingleton()->GetTheme();

	uint32_t effectFailed = EffectManager::GetSingleton().IsInitialized() ? EffectManager::GetSingleton().GetFailedEffectCount() : 0;

	const ImVec4 accent = ((failed || native.failed) && !hide) || effectFailed ? themeSettings.StatusPalette.Error : themeSettings.StatusPalette.InfoColor;

	// Feature compiles are routine readout, so they follow the same VR immersion setting.
	const bool showFeatureProgress = s_featureShadersPending && !(globals::game::isVR && shaderCache->backgroundCompilation &&
																	Menu::GetSingleton()->GetSettings().HideCompilationHUDInVR);

	if (progress.Pending() || native.compiling) {
		// VR immersion: suppress only the routine background-compile readout; the
		// blocking-compile path and anything exceptional still show below.
		const bool hideRoutineHud = globals::game::isVR && shaderCache->backgroundCompilation &&
		                            Menu::GetSingleton()->GetSettings().HideCompilationHUDInVR;
		const bool hasExceptionalInfo = shaderCache->IsDiskCacheHeld() || shaderCache->HasFeatureSetChanges() || FeatureIssues::CountLoadFailures() > 0 ||
		                                (failed && !hide) || effectFailed || state->IsDeveloperMode();
		if (hideRoutineHud && !hasExceptionalInfo)
			return;

		if (!BeginShaderStatusCard(ImVec2(pos, pos))) {
			EndShaderStatusCard(accent);
			return;
		}
		const float barWidth = ImGui::CalcItemWidth();
		if (native.compiling && !progress.Pending()) {
			const auto ratio = static_cast<float>(native.completed) / static_cast<float>(native.total);
			const auto count = fmt::format("{}/{}", native.completed, native.total);
			ImGui::TextUnformatted(T("overlay.compiling_dx12", "Compiling DX12 pipelines"));
			DrawShaderProgressBar(ratio, barWidth, count.c_str());
		} else if (!hideRoutineHud) {
			std::string compilePrefix = shaderCache->backgroundCompilation ? T("overlay.background_prefix", "Background ") : "";
			std::string shaderStats = shaderCache->GetShaderStatsString(!state->IsDeveloperMode());
			const auto* title = progress.batch.compiling ?
			                        T("overlay.compiling_shaders", "{}Compiling Shaders: {}") :
			                        T("overlay.loading_shaders", "{}Loading Shaders: {}");
			auto progressTitle = std::vformat(title, std::make_format_args(compilePrefix, shaderStats));
			const float percent = totalShaders > 0 ? static_cast<float>(compiledShaders) / static_cast<float>(totalShaders) : 0.0f;
			auto progressOverlay = fmt::format("{}/{} ({:2.1f}%)", compiledShaders, totalShaders, 100 * percent);
			ImGui::TextUnformatted(progressTitle.c_str());
			DrawShaderProgressBar(percent, barWidth, progressOverlay.c_str());
		}
		if (showFeatureProgress)
			DrawFeatureShaderProgress(progress.batch.standaloneCompiling, barWidth);
		if (shaderCache->HasFeatureSetRevertPending()) {
			ImGui::TextColored(themeSettings.StatusPalette.Warning, "%s",
				T("overlay.revert_pending",
					"Previous cache restored.\n"
					"Restart to use it."));
		} else if (shaderCache->HasFeatureSetChanges()) {
			if (shaderCache->HasFeatureSetCacheBackup()) {
				ImGui::TextColored(themeSettings.StatusPalette.Warning, "%s",
					T("overlay.feature_changed_backup",
						"Feature setup changed. Building a new shader cache for this setup.\n"
						"Previous cache saved."));
			} else {
				ImGui::TextColored(themeSettings.StatusPalette.Warning, "%s",
					T("overlay.feature_changed_no_backup",
						"Feature setup changed. Building shaders in memory until the cache can be rebuilt.\n"
						"Previous cache is not available for restore."));
			}
		} else if (shaderCache->IsDiskCacheHeld()) {
			ImGui::TextColored(themeSettings.StatusPalette.Warning, "%s",
				T("overlay.cache_held",
					"Saved shader cache cannot be used.\n"
					"A required feature is missing or failed to load."));
		}
		// Surface bad-install feature problems during the compile itself; otherwise
		// the user only learns from the Feature Issues tab after baking the wrong set.
		if (const size_t issueCount = FeatureIssues::CountLoadFailures()) {
			ImGui::TextColored(themeSettings.StatusPalette.Error,
				T("overlay.feature_issues_compiling",
					"WARNING: %zu feature(s) failed to load (bad install or version mismatch).\n"
					"Quit, fix them in the menu's Feature Issues tab, and restart - compiling now\n"
					"bakes the wrong shaders and you will have to recompile after fixing."),
				issueCount);
		}
		if (state->IsDeveloperMode()) {
			int32_t threadLimit = shaderCache->backgroundCompilation ? shaderCache->backgroundCompilationThreadCount : shaderCache->compilationThreadCount;
			int compilationRunning = (int)shaderCache->compilationPool.get_tasks_running();
			int heavyInFlight = shaderCache->GetHeavyTasksInFlight();
			int heavyLimit = static_cast<int>(Util::GetPerformanceCoreCount());
			uint64_t slow = shaderCache->GetSlowTasks();
			uint64_t verySlow = shaderCache->GetVerySlowTasks();
			ImGui::Text(T("overlay.threads_status", "Threads: %d / %d limit | Heavy: %d / %d P-cores | %d workers"),
				compilationRunning,
				threadLimit,
				heavyInFlight,
				heavyLimit,
				(int)shaderCache->compilationPool.get_thread_count());
			if (slow > 0) {
				ImGui::Text(T("overlay.slow_shaders", "Slow shaders: %llu (very slow: %llu)"), slow, verySlow);
			}
		}
		if (progress.Pending() && !shaderCache->backgroundCompilation && shaderCache->menuLoaded) {
			const char* skipKeyName = keyIdToString(Menu::GetSingleton()->GetSettings().SkipCompilationKey);
			auto skipShadersText = std::vformat(
				T("overlay.skip_compilation", "Press {} to proceed without completing shader compilation. "),
				std::make_format_args(skipKeyName));
			ImGui::TextUnformatted(skipShadersText.c_str());
			ImGui::TextUnformatted(T("overlay.uncompiled_warning", "WARNING: Uncompiled shaders will have visual errors or cause stuttering when loading."));
		}
		if (failed && !hide)
			DrawShaderCompilationFailures(failed, themeSettings);
		DrawEffects11Errors(themeSettings);

		EndShaderStatusCard(accent);
		return;
	}

	if (((failed || native.failed) && !hide) || effectFailed) {
		if (!BeginShaderStatusCard(ImVec2(pos, pos))) {
			EndShaderStatusCard(accent);
			return;
		}

		if (showFeatureProgress)
			DrawFeatureShaderProgress(progress.batch.standaloneCompiling);
		if (native.failed && !hide)
			ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", T("overlay.dx12_pipeline_failed", "DX12 pipeline preparation failed. Check OpenShaders.log."));
		DrawShaderCompilationFailures(failed, themeSettings);
		DrawEffects11Errors(themeSettings);

		EndShaderStatusCard(accent);
	} else if (showFeatureProgress) {
		if (!BeginShaderStatusCard(ImVec2(pos, pos))) {
			EndShaderStatusCard(accent);
			return;
		}
		DrawFeatureShaderProgress(progress.batch.standaloneCompiling);
		EndShaderStatusCard(accent);
	}
}

void OverlayRenderer::RenderFeatureOverlays()
{
	// load overlays
	for (Feature* feat : Feature::GetFeatureList()) {
		if (feat && feat->loaded) {
			if (auto* overlay = dynamic_cast<OverlayFeature*>(feat)) {
				overlay->DrawOverlay();
			}
		}
	}
}

void OverlayRenderer::HandleABTesting()
{
	// A/B Testing management
	auto* abTestingManager = ABTestingManager::GetSingleton();
	abTestingManager->Update();

	// Always update test data during TEST phase, regardless of overlay visibility
	if (abTestingManager->IsEnabled()) {
		globals::features::performanceOverlay.UpdateAllShaderTestData();

		// Add A/B test aggregator data collection here
		auto& overlay = globals::features::performanceOverlay;
		auto [mainRows, summaryRows] = overlay.BuildDrawCallRows();
		std::vector<DrawCallRow> allRows = mainRows;
		allRows.insert(allRows.end(), summaryRows.begin(), summaryRows.end());

		// Update the A/B test aggregator with current frame data
		abTestingManager->RecordFrame(allRows);
	}

	// Draw A/B testing overlay
	abTestingManager->DrawOverlayUI();
}

void OverlayRenderer::FinalizeImGuiFrame()
{
	if (auto* menu = globals::menu)
		Util::CursorLoader::UpdateNativeCursor(*menu);
	if (auto* menu = Menu::GetSingleton();
		menu && menu->GetSettings().Theme.UseCustomCursor && Util::CursorLoader::GetLoadedCount() > 0) {
		Util::CursorLoader::DrawCustomCursor(*menu);
	}

	ImGui::Render();

	auto* drawData = ImGui::GetDrawData();
	if (!RenderDesktopMirror(drawData) && (IsMenuBackgroundHidden() || !BackgroundBlur::RenderDrawData(drawData)))
		ImGui_ImplDX11_RenderDrawData(drawData);

	// Render the same draw data into the ImGuiVRHelper's panel RTV so the
	// helper can composite our menu as a 3D quad in the HMD. The helper owns
	// VR overlay compositing — Community Shaders no longer submits its own.
	globals::features::vr.RenderHelperToPanel();
}

bool OverlayRenderer::RenderDesktopMirror(ImDrawData* drawData)
{
	pendingDesktopMirror.Reset();
	pendingDesktopMirrorSource = nullptr;
	uint32_t panelWidth = 0;
	uint32_t panelHeight = 0;
	const bool helperPanelActive = globals::game::isVR && globals::features::vr.GetHelperPanelSize(panelWidth, panelHeight);
	if (!helperPanelActive || !drawData || !globals::d3d::swapChain || !globals::features::vr.settings.FitMenuToDesktop)
		return false;
	if (globals::features::upscaling.d3d12SwapChainActive ||
		(globals::features::hdrDisplay.loaded && globals::features::hdrDisplay.settings.enableHDR))
		return false;

	DXGI_SWAP_CHAIN_DESC swapChainDesc{};
	if (FAILED(globals::d3d::swapChain->GetDesc(&swapChainDesc)))
		return false;
	if (!IsSupportedDesktopMirrorFormat(swapChainDesc.BufferDesc.Format))
		return false;

	const ImVec2 desktopSize(
		static_cast<float>(swapChainDesc.BufferDesc.Width),
		static_cast<float>(swapChainDesc.BufferDesc.Height));
	const double sourceWidth = static_cast<double>(drawData->DisplaySize.x) * drawData->FramebufferScale.x;
	const double sourceHeight = static_cast<double>(drawData->DisplaySize.y) * drawData->FramebufferScale.y;
	const bool sourceCanvasValid = std::isfinite(sourceWidth) && std::isfinite(sourceHeight) && sourceWidth > 0.0 && sourceHeight > 0.0;
	const bool dimensionsDiffer = !sourceCanvasValid || std::abs(desktopSize.x - sourceWidth) > 0.5 || std::abs(desktopSize.y - sourceHeight) > 0.5;
	if (!dimensionsDiffer || BackgroundBlur::HasHDRSceneImageCallback(drawData))
		return false;

	// Fit the helper-sized canvas for the desktop target; keep the original for the HMD panel.
	if (!pendingDesktopMirror.Build(*drawData, desktopSize))
		return false;

	pendingDesktopMirrorSource = drawData;
	return true;
}

void OverlayRenderer::RenderDesktopMirrorAtPresent(IDXGISwapChain* swapChain, const bool hdrReady, const bool frameGenActive)
{
	const auto clearPending = []() {
		pendingDesktopMirror.Reset();
		pendingDesktopMirrorSource = nullptr;
	};
	if (!pendingDesktopMirror.Get())
		return;
	const SKSE::stl::scope_exit consumePending([&]() noexcept {
		pendingDesktopMirror.Reset();
		pendingDesktopMirrorSource = nullptr;
	});
	if (!swapChain || !pendingDesktopMirrorSource || hdrReady || frameGenActive || globals::features::upscaling.d3d12SwapChainActive ||
		(globals::features::hdrDisplay.loaded && globals::features::hdrDisplay.settings.enableHDR)) {
		clearPending();
		return;
	}
	if (!globals::d3d::device || !globals::d3d::context) {
		clearPending();
		return;
	}

	DXGI_SWAP_CHAIN_DESC swapChainDesc{};
	if (FAILED(swapChain->GetDesc(&swapChainDesc))) {
		clearPending();
		return;
	}
	UINT bufferIndex = 0;
	winrt::com_ptr<IDXGISwapChain3> swapChain3;
	if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(swapChain3.put())))) {
		bufferIndex = swapChain3->GetCurrentBackBufferIndex();
	} else if (swapChainDesc.BufferCount > 1 && swapChainDesc.SwapEffect != DXGI_SWAP_EFFECT_DISCARD) {
		clearPending();
		return;
	}

	winrt::com_ptr<ID3D11Texture2D> backBuffer;
	if (FAILED(swapChain->GetBuffer(bufferIndex, IID_PPV_ARGS(backBuffer.put()))) || !backBuffer) {
		clearPending();
		return;
	}
	D3D11_TEXTURE2D_DESC backBufferDesc{};
	backBuffer->GetDesc(&backBufferDesc);
	auto* mirrorDrawData = pendingDesktopMirror.Get();
	const bool fitsMirror = mirrorDrawData && IsSupportedDesktopMirrorFormat(backBufferDesc.Format) && backBufferDesc.SampleDesc.Count == 1 &&
	                        static_cast<float>(backBufferDesc.Width) == mirrorDrawData->DisplaySize.x &&
	                        static_cast<float>(backBufferDesc.Height) == mirrorDrawData->DisplaySize.y;

	winrt::com_ptr<ID3D11RenderTargetView> backBufferRTV;
	if (FAILED(globals::d3d::device->CreateRenderTargetView(backBuffer.get(), nullptr, backBufferRTV.put()))) {
		clearPending();
		return;
	}
	Util::SetResourceName(backBufferRTV.get(), "OverlayRenderer::DesktopMirror RTV");

	auto context = globals::d3d::context;
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rawPreviousRTVs{};
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> previousRTVs{};
	winrt::com_ptr<ID3D11DepthStencilView> previousDSV;
	context->OMGetRenderTargets(static_cast<UINT>(rawPreviousRTVs.size()), rawPreviousRTVs.data(), previousDSV.put());
	for (size_t i = 0; i < rawPreviousRTVs.size(); ++i)
		previousRTVs[i].attach(rawPreviousRTVs[i]);
	D3D11_VIEWPORT previousViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
	UINT previousViewportCount = ARRAYSIZE(previousViewports);
	context->RSGetViewports(&previousViewportCount, previousViewports);
	D3D11_RECT previousScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
	UINT previousScissorCount = ARRAYSIZE(previousScissors);
	context->RSGetScissorRects(&previousScissorCount, previousScissors);
	const SKSE::stl::scope_exit restoreOutput([&]() noexcept {
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
		for (size_t i = 0; i < previousRTVs.size(); ++i)
			targets[i] = previousRTVs[i].get();
		context->OMSetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), previousDSV.get());
		context->RSSetViewports(previousViewportCount, previousViewports);
		context->RSSetScissorRects(previousScissorCount, previousScissors);
	});

	auto* target = backBufferRTV.get();
	context->OMSetRenderTargets(1, &target, nullptr);
	const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(backBufferDesc.Width), static_cast<float>(backBufferDesc.Height), 0.0f, 1.0f };
	context->RSSetViewports(1, &viewport);
	const D3D11_RECT scissor{ 0, 0, static_cast<LONG>(backBufferDesc.Width), static_cast<LONG>(backBufferDesc.Height) };
	context->RSSetScissorRects(1, &scissor);

	CS_GPU_PASS("OverlayRenderer::DesktopMirror");
	if (!fitsMirror) {
		ImGui_ImplDX11_RenderDrawData(pendingDesktopMirrorSource);
		return;
	}
	if (IsMenuBackgroundHidden() || !BackgroundBlur::RenderDrawDataForDesktopMirror(mirrorDrawData, *pendingDesktopMirrorSource))
		ImGui_ImplDX11_RenderDrawData(mirrorDrawData);
	clearPending();
}

void OverlayRenderer::RenderFirstTimeSetupOverlay()
{
	if (HomePageRenderer::ShouldShowFirstTimeSetup()) {
		HomePageRenderer::RenderFirstTimeSetupDialog();
	}
}

void OverlayRenderer::RenderShaderBlockingStatus()
{
	auto shaderCache = globals::shaderCache;
	auto state = globals::state;

	if (!state->IsDeveloperMode() || shaderCache->blockedKey.empty()) {
		return;
	}

	const float scale = Util::GetUIScale();
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * scale;

	// Stack below shader compilation window if visible
	float yPos = pos;
	if (auto* shaderWin = ImGui::FindWindowByName("ShaderCompilationInfo")) {
		if (shaderWin->Active) {
			yPos = shaderWin->Pos.y + shaderWin->Size.y + ImGui::GetStyle().ItemSpacing.y;
		}
	}
	// Also stack below water cache overlay if visible
	if (auto* waterWin = ImGui::FindWindowByName("UWCacheCreationInfo")) {
		if (waterWin->Active && waterWin->Pos.y + waterWin->Size.y > yPos) {
			yPos = waterWin->Pos.y + waterWin->Size.y + ImGui::GetStyle().ItemSpacing.y;
		}
	}
	ImGui::SetNextWindowPos(ImVec2(pos, yPos));
	if (!ImGui::Begin("ShaderBlockingInfo", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
		ImGui::End();
		return;
	}

	Util::Text::Error("%s", T("overlay.shader_blocking_active", "Shader Blocking Active"));
	ImGui::Text(T("overlay.blocked_key", "Blocked: %s"), shaderCache->blockedKey.c_str());

	// Try to get more details from active shaders
	auto activeShaders = shaderCache->GetActiveShaders();

	// Find the index of the blocked shader in the active list (or show N/A if not found)
	size_t blockedIndex = 0;
	bool foundBlocked = false;
	for (size_t i = 0; i < activeShaders.size(); ++i) {
		if (activeShaders[i].key == shaderCache->blockedKey) {
			blockedIndex = i + 1;  // 1-based indexing for display
			foundBlocked = true;
			break;
		}
	}

	if (foundBlocked) {
		ImGui::Text(T("overlay.blocked_index", "Index: %zu/%zu"), blockedIndex, activeShaders.size());
	} else {
		ImGui::Text(T("overlay.blocked_index_na", "Index: N/A (%zu active)"), activeShaders.size());
	}

	for (const auto& shader : activeShaders) {
		if (shader.key == shaderCache->blockedKey) {
			ImGui::Text(T("overlay.blocked_shader_detail", "Type: %s | Class: %s | Descriptor: 0x%X"),
				magic_enum::enum_name(shader.shaderType).data(),
				magic_enum::enum_name(shader.shaderClass).data(),
				shader.descriptor);
			break;
		}
	}

	ImGui::End();
}
