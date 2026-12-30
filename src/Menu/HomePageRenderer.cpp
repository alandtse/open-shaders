#include "HomePageRenderer.h"
#include "PCH.h"

#include <imgui.h>

#include "CSEditor/Browser/BrowserWidgets.h"
#include "Feature.h"
#include "FeatureConstraints.h"
#include "FeatureIssues.h"
#include "Features/PerformanceOverlay.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Integrity.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "Menu/IconLoader.h"
#include "Menu/IssuesPageRenderer.h"
#include "Menu/MenuIcons.h"
#include "Menu/MenuLinks.h"
#include "Menu/PerformanceRenderer.h"
#include "Menu/PresetsPageRenderer.h"
#include "Menu/ProfilingRenderer.h"
#include "Menu/SettingsPageRenderer.h"
#include "Menu/SettingsSections.h"
#include "Menu/SettingsTabRenderer.h"
#include "Plugin.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "State.h"
#include "ThemeManager.h"
#include "Utils/Format.h"
#include "Utils/UIAnim.h"

// Static member definitions
bool HomePageRenderer::isFirstTimeSetupShown = false;

bool HomePageRenderer::attentionRequested = false;

void HomePageRenderer::FocusNeedsAttention()
{
	attentionRequested = true;
}

namespace
{
	float LeadingTextInset(const char* text)
	{
		unsigned int codepoint = 0;
		ImTextCharFromUtf8(&codepoint, text, nullptr);
		auto* baked = ImGui::GetFontBaked();
		return baked ? std::round(Icons::GetGlyphInkBounds(codepoint, baked).x * ImGui::GetFontSize() / baked->Size) : 0.0f;
	}

	float DashboardTitle(const char* text, bool fitWidth = false)
	{
		MenuFonts::FontRoleGuard font(Menu::FontRole::Title);
		const float titleScale = globals::menu->GetFeatureTitleScale();
		ImGui::SetWindowFontScale(titleScale);
		if (fitWidth) {
			const float width = ImGui::CalcTextSize(text).x;
			if (width > ImGui::GetContentRegionAvail().x)
				ImGui::SetWindowFontScale(titleScale * ImGui::GetContentRegionAvail().x / width);
		}
		const float textStart = std::floor(ImGui::GetCursorScreenPos().x) + LeadingTextInset(text);
		if (fitWidth)
			ImGui::TextUnformatted(text);
		else
			ImGui::TextWrapped("%s", text);
		ImGui::SetWindowFontScale(1.0f);
		return textStart;
	}

	void RenderPresetSummary()
	{
		auto& catalog = UnifiedPresetCatalog::GetSingleton();
		const auto* pack = catalog.FindPack(catalog.GetActivePackId());
		DashboardTitle(pack ? pack->name.c_str() : T("menu.home.preset_none", "No active preset"));
		const auto count = catalog.GetBaselinePackIds().size();
		Util::Text::WrappedDisabled("%s", I18n::GetSingleton()->Format("menu.home.base_settings_count",
																  { { "count", std::to_string(count) } }, "{count} Base Settings presets enabled")
											  .c_str());
		ImGui::Spacing();
		if (Util::LabeledButton("##BrowsePresets", Icons::TI(MenuIcons::kPresets), T("menu.home.browse_presets", "Browse presets")))
			globals::menu->SelectFeatureMenu(std::string(MenuPageIds::kPresets));
		PresetsPageRenderer::DrawAutoApplyCheckbox();
	}

	void RenderPerformanceSummary(float cardHeight)
	{
		const auto& io = ImGui::GetIO();
		if (ImGui::BeginTable("##FrameMetrics", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) {
			ImGui::TableNextColumn();
			DashboardTitle(std::format("{:.0f} FPS", io.Framerate).c_str());
			Util::AddTooltip(T("menu.home.frame_rate_hint", "Rendered frames per second, before frame generation."));
			ImGui::TableNextColumn();
			DashboardTitle(std::format("{:.2f} ms", io.Framerate > 0.0f ? 1000.0f / io.Framerate : 0.0f).c_str());
			ImGui::EndTable();
		}
		static std::string profileName;
		static double nextProfileRefresh = 0.0;
		const double now = ImGui::GetTime();
		const double refreshInterval = ThemeManager::Constants::HOME_PROFILE_REFRESH_SECONDS;
		if (profileName.empty() || now >= nextProfileRefresh || now + refreshInterval < nextProfileRefresh) {
			profileName = PerformanceRenderer::GetCurrentProfileName();
			nextProfileRefresh = now + refreshInterval;
		}
		const auto profile = I18n::GetSingleton()->Format("menu.home.performance_preset", { { "profile", profileName } }, "Preset: {profile}");
		const auto* profiling = T("menu.features.profiling", "Profiling");
		const auto& style = ImGui::GetStyle();
		const float presetWidth = ImGui::CalcTextSize(profile.c_str()).x + style.FramePadding.x * 2.0f;
		const float buttonsWidth = Util::MeasureLabeledButton(Icons::TI(MenuIcons::kProfiling), profiling) + style.ItemSpacing.x + presetWidth;
		const float footerHeight = ImGui::GetFrameHeightWithSpacing() * (buttonsWidth > ImGui::GetContentRegionAvail().x ? 2.0f : 1.0f);
		const float graphHeight = std::max(ImGui::GetTextLineHeightWithSpacing() * ThemeManager::Constants::HOME_GRAPH_LINES,
			cardHeight - ImGui::GetCursorPosY() - ImGui::GetCurrentWindow()->WindowPadding.y - footerHeight);
		const float footerY = ImGui::GetCursorPosY() + graphHeight + style.ItemSpacing.y;
		ProfilingRenderer::RenderCompactGraph(graphHeight);
		if (ImGui::IsItemHovered()) {
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				globals::menu->SelectFeatureMenu(std::string(MenuPageIds::kProfiling), "profiling");
		}
		ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), footerY));
		if (Util::LabeledButton("##OpenProfiling", Icons::TI(MenuIcons::kProfiling), profiling))
			globals::menu->SelectFeatureMenu(std::string(MenuPageIds::kProfiling), "profiling");
		BrowserUI::SameLineIfFits(presetWidth);
		if (Util::Button(profile.c_str(), ImVec2(presetWidth, ImGui::GetFrameHeight())))
			globals::menu->SelectFeatureMenu(std::string(MenuPageIds::kProfiling), "performance-presets");
	}

	void RenderShaderSummary()
	{
		auto* cache = globals::shaderCache;
		const auto progress = cache->GetTaskProgress();
		const auto* status = !cache->IsEnabled()      ? T("menu.home.shaders_disabled", "Shaders disabled") :
		                     cache->IsDiskCacheHeld() ? T("menu.home.cache_waiting", "Waiting for a cache decision") :
		                     progress.Pending()       ? (progress.batch.compiling ?
																T("menu.home.shaders_compiling", "Building shaders") :
																T("menu.home.shaders_loading", "Loading shaders")) :
		                     progress.failed > 0      ? T("menu.home.shaders_failed", "Shaders need attention") :
		                                                T("menu.home.shaders_ready", "Idle");
		DashboardTitle(status);
		ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.home.shader_tasks",
														 { { "done", std::to_string(progress.successful + progress.failed) }, { "total", std::to_string(progress.total) },
															 { "failed", std::to_string(progress.failed) } },
														 "{done}/{total} tasks completed, {failed} failed")
									 .c_str());
		ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.home.disk_cache",
														 { { "status", cache->IsDiskCacheActive() ? T("common.active", "Active") : T("common.inactive", "Inactive") } }, "Disk cache: {status}")
									 .c_str());
		const auto usage = globals::state->enableContentStore.load(std::memory_order_relaxed) ? cache->GetCachedContentStoreUsage() : std::nullopt;
		if (usage) {
			const auto store = I18n::GetSingleton()->Format("menu.home.content_store_usage",
				{ { "count", std::to_string(usage->blobs) }, { "size", Util::FormatFileSize(usage->bytes) }, { "cap", Util::FormatFileSize(usage->maxBytes) } },
				"Persistent store: {count} shaders, {size} (limit {cap})");
			const float width = ImGui::CalcTextSize(store.c_str()).x;
			const float available = std::max(1.0f, ImGui::GetContentRegionAvail().x);
			if (width > available)
				ImGui::PushFont(nullptr, GImGui->FontSizeBase * available / width);
			ImGui::TextUnformatted(store.c_str());
			if (width > available)
				ImGui::PopFont();
			ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.advanced.content_store_hits", { { "count", std::to_string(cache->GetContentStoreHitTasks()) } }, "Restored this session: {count}").c_str());
		}
		ImGui::Spacing();
		if (Util::LabeledButton("##ShaderSettings", Icons::TI(MenuIcons::kShaders), T("menu.settings.nav_shaders_cache", "Shaders & Cache")))
			SettingsPageRenderer::OpenSection(SettingsSectionIds::kShadersCache);
	}

	void RenderGpuSummary()
	{
		auto& upscaling = globals::features::upscaling;
		const bool enabled = upscaling.loaded && !globals::state->IsFeatureDisabled(upscaling.GetShortName());
		DashboardTitle(globals::state->adapterDescription.c_str(), true);
		ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.footer.d3d12_swap_chain",
														 { { "status", globals::features::upscaling.d3d12SwapChainActive ? T("common.active", "Active") : T("common.inactive", "Inactive") } },
														 "D3D12 Swap Chain: {status}")
									 .c_str());
		const auto method = enabled ? upscaling.GetUpscaleMethod() : Upscaling::UpscaleMethod::kNONE;
		const char* methodName = T("feature.upscaling.none", "None");
		switch (method) {
		case Upscaling::UpscaleMethod::kTAA:
			methodName = "TAA";
			break;
		case Upscaling::UpscaleMethod::kDLSS:
			methodName = "NVIDIA DLSS";
			break;
		case Upscaling::UpscaleMethod::kFSR:
			methodName = "AMD FSR";
			break;
		default:
			break;
		}
		ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.home.upscaling_method", { { "method", methodName } }, "Upscaling: {method}").c_str());
		if (method != Upscaling::UpscaleMethod::kNONE) {
			ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.home.render_scale",
															 { { "scale", std::format("{:.0f}", upscaling.resolutionScale.x * 100.0f) } }, "Render scale: {scale}%")
										 .c_str());
		}
		std::string frameGeneration = T("menu.home.frame_generation_disabled", "Disabled");
		if (enabled && upscaling.settings.frameGenerationMode != 0) {
			const auto frameGenMethod = upscaling.GetFrameGenMethod();
			frameGeneration = frameGenMethod == Upscaling::FrameGenMethod::kNone ? T("menu.home.frame_generation_unavailable", "Unavailable") :
			                                                                       std::format("{} ({}x)", frameGenMethod == Upscaling::FrameGenMethod::kDLSSG ? "NVIDIA DLSS-G" : "AMD FSR",
																					   upscaling.GetFrameGenerationMultiplier());
		}
		ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.home.frame_generation", { { "status", frameGeneration } }, "Frame generation: {status}").c_str());
		ImGui::Spacing();
		if (Util::LabeledButton("##Upscaling", Icons::TI(ICON_TI_DEVICE_DESKTOP), T("feature.upscaling.name", "Upscaling")))
			globals::menu->SelectFeatureMenu(globals::features::upscaling.GetShortName());
	}

	void RenderGameSummary()
	{
		DashboardTitle(globals::game::isVR ? T("menu.home.game_vr", "Skyrim VR") : T("menu.home.game_se", "Skyrim Special Edition"));
		ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.home.game_version",
														 { { "version", Util::GetFormattedVersion(REL::Module::get().version()) } }, "Game version: {version}")
									 .c_str());
		const auto* runtime = globals::game::isVR                                   ? T("menu.home.runtime_vr", "Virtual Reality (VR)") :
		                      REL::Module::GetRuntime() == REL::Module::Runtime::AE ? T("menu.home.runtime_ae", "Anniversary Edition (AE)") :
		                                                                              T("menu.home.runtime_se", "Special Edition (SE)");
		Util::Text::WrappedDisabled("%s", I18n::GetSingleton()->Format("menu.home.runtime", { { "runtime", runtime } }, "Runtime: {runtime}").c_str());
		ImGui::Spacing();
		if (Util::LabeledButton("##Keybindings", Icons::TI(MenuIcons::kSettings), T("menu.settings.nav_keybindings", "Keybindings")))
			SettingsPageRenderer::OpenSection(SettingsSectionIds::kKeybindings);
	}
	void DrawFAQAnswer(const char* text)
	{
		const float indent = ImGui::GetTreeNodeToLabelSpacing();
		ImGui::Indent(indent);
		ImGui::TextWrapped("%s", text);
		ImGui::Unindent(indent);
	}

	/** @brief The first INTEGRITY_TOOLTIP_MAX_FILES paths one per line, then how many more there are. */
	std::string ListPaths(const std::vector<std::string>& paths)
	{
		const size_t shown = std::min(paths.size(), ThemeManager::Constants::INTEGRITY_TOOLTIP_MAX_FILES);
		std::string text = paths | std::views::take(shown) | std::views::join_with('\n') | std::ranges::to<std::string>();
		if (paths.size() > shown)
			text += "\n" + I18n::GetSingleton()->Format("menu.home.integrity_more_files", { { "count", std::to_string(paths.size() - shown) } }, "and {count} more");
		return text;
	}

	/** @brief Needs Attention entry for shaders that differ from the ones this DLL was built with. */
	void RenderModifiedShadersEntry(const std::vector<std::string>& modifiedShaders)
	{
		ImGui::TextWrapped("%s", I18n::GetSingleton()->Format("menu.home.integrity_shaders", { { "count", std::to_string(modifiedShaders.size()) } }, "{count} shader files differ from this version").c_str());
		std::string tooltip = T("menu.home.integrity_shaders_tooltip",
			"Another mod overwrites these {brand} files, or they were edited. Reinstall {brand} or remove the mod that overwrites them.");
		tooltip += "\n\n" + ListPaths(modifiedShaders);
		Util::AddTooltip(tooltip.c_str());
	}

	void RenderFAQContents()
	{
		constexpr auto flags = ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_SpanAvailWidth;
		// FAQ items with collapsible headers
		if (ImGui::TreeNodeEx(T("menu.faq.q1", "What is {brand}?"), flags)) {
			DrawFAQAnswer(T("menu.faq.a1",
				"{brand} is a fork of Community Shaders that ships features the upstream project "
				"has not yet released. Both projects are comprehensive graphics enhancement frameworks "
				"for Skyrim that provide advanced lighting, materials, and visual effects. They're "
				"designed to be modular, letting you enable only the features you want while "
				"maintaining good performance. This fork preserves the upstream runtime layout so user "
				"settings and themes are compatible."));
		}

		if (ImGui::TreeNodeEx(T("menu.faq.q2", "How do I configure features?"), flags)) {
			DrawFAQAnswer(T("menu.faq.a2",
				"Each feature can be found in the left sidebar menu. Click on any feature to access its "
				"settings. Most features include presets and detailed tooltips to help you understand "
				"what each setting does."));
		}

		if (ImGui::TreeNodeEx(T("menu.faq.q4", "I have \"Failed Shaders\" when compiling?"), flags)) {
			DrawFAQAnswer(T("menu.faq.a4",
				"Failed shaders are usually caused by mixed file versions. Ensure all features are up to date "
				"and avoid mixing files from test builds or outdated versions. Please review 'Needs attention' on Home "
				"and/or Wiki for more information. Update your features and remove any obsolete features."));
		}

		if (ImGui::TreeNodeEx(T("menu.faq.q5", "How do I improve performance?"), flags)) {
			DrawFAQAnswer(T("menu.faq.a5",
				"Start by enabling the Performance Overlay to monitor your FPS. Consider disabling "
				"expensive features like Screen Space GI or reducing quality settings. The Upscaling "
				"feature also includes options that can improve performance."));
		}

		if (ImGui::TreeNodeEx(T("menu.faq.q6", "Is {brand} compatible with ENB?"), flags)) {
			DrawFAQAnswer(T("menu.faq.a6",
				"No, {brand} (like upstream Community Shaders) is not compatible with ENB. The "
				"plugin will automatically disable itself if ENB is detected."));
		}

		if (ImGui::TreeNodeEx(T("menu.faq.q8", "I would like to help develop {brand}."), flags)) {
			DrawFAQAnswer(T("menu.faq.a8",
				"{brand} is open source. Check out the upstream GitHub wiki for contribution "
				"guidelines on the shared architecture; open issues and PRs against this repository for "
				"fork-specific work, or against upstream Community Shaders for changes that benefit both "
				"projects. Whether you're interested in shader programming, C++ development, or "
				"documentation, there's always something to contribute."));
		}

		if (ImGui::TreeNodeEx(T("menu.faq.q9", "Is {brand} open source?"), flags)) {
			DrawFAQAnswer(T("menu.faq.a9",
				"Yes! {brand} is completely open source and available on GitHub, as is upstream "
				"Community Shaders. You can view the source code, report issues, suggest features, and "
				"contribute to either project. Both are licensed under GPL, ensuring they remain free and "
				"open for everyone. Branding materials and assets (icons, Nexus branding, typography, etc.) "
				"are not covered by the GPL Licence. Any included assets may not be used without explicit "
				"permission."));
		}
	}
}

void HomePageRenderer::RenderHomePage()
{
	if (ImGui::BeginChild("HomePage")) {
		const float titleX = ImGui::GetCursorPosX();
		ImGui::SetCursorPosX(titleX + ImGui::GetStyle().FramePadding.x);
		const float titleTextStart = DashboardTitle(T("menu.features.home", "Home"));
		ImGui::SetCursorPosX(titleX);

		const auto featureIssues = IssuesPageRenderer::GetFeatureIssueCount();
		const auto presetNotices = IssuesPageRenderer::GetPresetNoticeCount();
		const auto constraints = IssuesPageRenderer::GetConstraintCount();
		const auto integrityIssues = IssuesPageRenderer::GetIntegrityIssueCount();
		auto* cache = globals::shaderCache;
		const bool hasProblems = featureIssues > 0 || constraints > 0 || integrityIssues > 0 || cache->GetFailedTasks() > 0 || cache->IsDiskCacheHeld() || cache->HasFeatureSetChanges() ||
		                         cache->GetWrongRuntimeCache() != Util::CacheInvalidation::CacheRuntime::Unknown;
		const bool needsAttention = hasProblems || presetNotices > 0;
		const char* status = needsAttention ? T("menu.home.needs_attention", "Needs attention") : T("menu.home.no_issues", "No issues detected");
		{
			const float buttonX = titleTextStart - LeadingTextInset(status) - ImGui::GetStyle().FramePadding.x + ThemeManager::Constants::HOME_STATUS_TEXT_OFFSET_PIXELS;
			ImGui::SetCursorPosX(ImGui::GetCursorPosX() + buttonX - ImGui::GetCursorScreenPos().x);
			auto statusStyle = Util::TransparentIconButtonStyle();
			ImGui::PushStyleColor(ImGuiCol_Text, hasProblems ? Util::Colors::GetError() : needsAttention ? Util::Colors::GetWarning() :
																										   Util::Colors::GetSuccess());
			const bool clicked = Util::LabeledButton("##Attention", Icons::TI(needsAttention ? MenuIcons::kIssues : ICON_TI_CIRCLE_CHECK), status, ImVec2(0, 0), true);
			ImGui::PopStyleColor();
			if (clicked || attentionRequested)
				ImGui::OpenPopup("##NeedsAttention");
			attentionRequested = false;
			BrowserUI::SameLineIfFits(ImGui::CalcTextSize(T("menu.home.saved", "Settings saved")).x);
			ImGui::TextColored(globals::state->HasUnsavedChanges() ? Util::Colors::GetUnsaved() : Util::Colors::GetSecondary(), "%s",
				globals::state->HasUnsavedChanges() ? T("menu.home.unsaved", "Unsaved settings") : T("menu.home.saved", "Settings saved"));
		}
		SettingsTabRenderer::RenderThemeUnsavedBanner();
		ImGui::Spacing();
		ImGui::Separator();
		const float minimumColumnWidth = ImGui::GetFontSize() * ThemeManager::Constants::HOME_CARD_MIN_WIDTH_EM;
		const float columnGap = ImGui::GetStyle().CellPadding.x * 2.0f;
		const int columns = std::clamp(static_cast<int>((ImGui::GetContentRegionAvail().x + columnGap) / (minimumColumnWidth + columnGap)), 1, 3);
		constexpr auto tableFlags = ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_NoSavedSettings;
		if (ImGui::BeginTable("##HomeDashboard", columns, tableFlags)) {
			const float cardHeight = ImGui::GetFrameHeightWithSpacing() * ThemeManager::Constants::HOME_CARD_HEIGHT_FRAMES;
			const auto nextCard = [&] {
				ImGui::TableNextColumn();
				ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, cardHeight), ImVec2(FLT_MAX, FLT_MAX));
			};
			nextCard();
			{
				Util::SectionCard card("##HomePerformance", MenuIcons::kProfiling, T("menu.features.performance", "Performance"));
				RenderPerformanceSummary(cardHeight);
			}
			nextCard();
			{
				Util::SectionCard card("##HomePresets", MenuIcons::kPresets, T("menu.features.presets", "Presets"));
				RenderPresetSummary();
			}
			nextCard();
			{
				Util::SectionCard card("##HomeShaders", MenuIcons::kShaders, T("menu.settings.card_shader_cache", "Shader Cache"));
				RenderShaderSummary();
			}
			nextCard();
			{
				Util::SectionCard card("##HomeGpu", MenuIcons::kGpu, T("menu.home.gpu", "GPU"));
				RenderGpuSummary();
			}
			nextCard();
			{
				Util::SectionCard card("##HomeGame", MenuIcons::kGame, T("menu.home.game", "Game"));
				RenderGameSummary();
			}
			nextCard();
			{
				Util::SectionCard card("##HomeFAQ", MenuIcons::kHelp, T("menu.faq.title", "Frequently Asked Questions"));
				ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, ImGui::GetStyle().ItemSpacing.y));
				const bool faqVisible = ImGui::BeginChild("##HomeFAQContents", ImVec2(0.0f, std::max(ImGui::GetTextLineHeightWithSpacing(), ImGui::GetContentRegionAvail().y)),
					ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
				ImGui::PopStyleVar();
				if (faqVisible)
					RenderFAQContents();
				ImGui::EndChild();
			}
			ImGui::EndTable();
		}
		ImGui::Spacing();
		RenderQuickLinksSection();
		ImGui::Spacing();

		const auto viewport = ImGui::GetWindowViewport();
		const ImVec2 popupSize(std::min(ImGui::GetFontSize() * ThemeManager::Constants::HOME_DETAIL_WIDTH_EM, viewport->WorkSize.x),
			viewport->WorkSize.y * ThemeManager::Constants::HOME_DETAIL_HEIGHT_RATIO);
		ImGui::SetNextWindowSizeConstraints(ImVec2(popupSize.x, 0.0f), popupSize);
		if (ImGui::BeginPopup("##NeedsAttention")) {
			DashboardTitle(T("menu.home.needs_attention", "Needs attention"));
			if (integrityIssues > 0)
				RenderModifiedShadersEntry(Integrity::GetReport()->modifiedShaders);
			if (featureIssues > 0) {
				BrowserUI::HelpMarkerRight(FeatureIssues::GetCleanupGuide().c_str());
				FeatureIssues::DrawFeatureIssuesUI();
			}
			if (presetNotices > 0) {
				ImGui::TextColored(Util::Colors::GetWarning(), "%s",
					I18n::GetSingleton()->Format("menu.home.preset_notices", { { "count", std::to_string(presetNotices) } }, "Preset notices: {count}").c_str());
				const char* dismiss = T("menu.home.preset_notices_dismiss", "Dismiss");
				BrowserUI::RightAlign(ImGui::CalcTextSize(dismiss).x);
				const bool dismissed = BrowserUI::Link("##DismissPresetNotices", dismiss);
				FeatureIssues::DrawPresetNotices();
				if (dismissed)
					FeatureIssues::DismissPresetNotices();
			}
			if (cache->GetFailedTasks() > 0)
				ImGui::TextWrapped("%s", T("menu.home.shader_failure_hint", "Some shaders failed to compile. Open Shaders & Cache for details and check the game log."));
			RenderWrongRuntimeCacheSection();
			RenderCacheMismatchSection();
			const bool listedConstraints = IssuesPageRenderer::RenderConstraintsSection();
			if (!needsAttention && !listedConstraints)
				ImGui::TextWrapped("%s", T("menu.home.no_issues", "No issues detected"));
			ImGui::EndPopup();
		}
	}
	ImGui::EndChild();
}

void HomePageRenderer::RenderQuickLinksSection()
{
	ImGui::Separator();
	const float available = ImGui::GetContentRegionAvail().x;
	using MenuLinks::Link;
	constexpr std::array links = { Link::NexusMods, Link::GitHub, Link::Wiki, Link::DeveloperWiki, Link::Discord };
	float rowWidth = ImGui::GetStyle().ItemSpacing.x * static_cast<float>(links.size() - 1);
	for (const auto link : links)
		rowWidth += BrowserUI::MeasureChip(MenuLinks::GetLabel(link), true);
	if (rowWidth < available)
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available - rowWidth) * 0.5f);
	for (size_t index = 0; index < links.size(); ++index) {
		const auto link = links[index];
		const char* label = MenuLinks::GetLabel(link);
		if (index > 0)
			BrowserUI::SameLineIfFits(BrowserUI::MeasureChip(label, true));
		ImGui::PushID(static_cast<int>(link));
		if (BrowserUI::Chip("##Link", label, Icons::TI(MenuIcons::kExternal)))
			MenuLinks::Open(link);
		ImGui::PopID();
		Util::AddTooltip(MenuLinks::GetUrl(link));
	}
}

void HomePageRenderer::RenderWrongRuntimeCacheSection()
{
	auto shaderCache = globals::shaderCache;
	if (!shaderCache)
		return;
	const auto cacheRuntime = shaderCache->GetWrongRuntimeCache();
	if (cacheRuntime == Util::CacheInvalidation::CacheRuntime::Unknown)
		return;

	auto menu = Menu::GetSingleton();
	ImGui::PushStyleColor(ImGuiCol_Text, menu ? menu->GetTheme().StatusPalette.Warning : ImVec4(1.0f, 0.8f, 0.2f, 1.0f));
	const bool headerOpen = ImGui::CollapsingHeader(T("menu.home.cache_wrong_runtime", "Wrong Shader Cache Installed"), ImGuiTreeNodeFlags_DefaultOpen);
	ImGui::PopStyleColor();
	if (!headerOpen)
		return;

	const bool cacheIsVR = cacheRuntime == Util::CacheInvalidation::CacheRuntime::VR;
	ImGui::TextWrapped("%s", cacheIsVR ?
								 T("menu.home.cache_wrong_runtime_vr", "The saved shader cache was built for Skyrim VR, but this is a Skyrim SE/AE install. None of its shaders can be reused, so everything is recompiling. Install the SE/AE shader cache.") :
								 T("menu.home.cache_wrong_runtime_flat", "The saved shader cache was built for Skyrim SE/AE, but this is a Skyrim VR install. None of its shaders can be reused, so everything is recompiling. Install the VR shader cache."));
	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();
}

void HomePageRenderer::RenderCacheMismatchSection()
{
	auto shaderCache = globals::shaderCache;
	if (!shaderCache || (!shaderCache->IsDiskCacheHeld() &&
							!shaderCache->HasFeatureSetChanges() &&
							!shaderCache->HasFeatureSetRevertPending() &&
							!shaderCache->HasPreviousDiskCache()))
		return;

	auto menu = Menu::GetSingleton();
	ImVec4 warningColor = menu ? menu->GetTheme().StatusPalette.Warning : ImVec4(1.0f, 0.8f, 0.2f, 1.0f);
	const bool featureSetChanged = shaderCache->HasFeatureSetChanges();
	const bool revertPending = shaderCache->HasFeatureSetRevertPending();
	const bool featureSetCacheBackedUp = shaderCache->HasFeatureSetCacheBackup();
	const bool previousCacheAvailable = shaderCache->HasPreviousDiskCache();
	const bool cacheHeld = shaderCache->IsDiskCacheHeld() && !featureSetChanged && !revertPending;
	const bool featureChangeHeld = shaderCache->IsDiskCacheHeld() && featureSetChanged && !featureSetCacheBackedUp;

	// With the cache in sync and only a rollback copy left over, nothing is wrong: offer it quietly.
	const bool rollbackOnly = !shaderCache->IsDiskCacheHeld() && !featureSetChanged && !revertPending;
	bool headerOpen;
	if (rollbackOnly) {
		headerOpen = ImGui::CollapsingHeader(T("menu.home.cache_previous_available", "Previous Shader Cache Available"));
	} else {
		ImGui::PushStyleColor(ImGuiCol_Text, warningColor);
		headerOpen = ImGui::CollapsingHeader(T("menu.home.cache_mismatch", "Shader Cache Mismatch Detected"), ImGuiTreeNodeFlags_DefaultOpen);
		ImGui::PopStyleColor();
	}
	if (!headerOpen)
		return;

	if (revertPending) {
		ImGui::TextColored(menu ? menu->GetTheme().StatusPalette.RestartNeeded : ImVec4(0.4f, 1.0f, 0.4f, 1.0f),
			"%s", T("menu.home.cache_mismatch_prev_restored", "Previous shader cache restored; restart to use it."));
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();
		return;
	}

	const char* descText = cacheHeld ?
	                           T("menu.home.cache_mismatch_desc", "A feature used by the saved shader cache is missing or failed to load. CS is keeping the saved disk cache unchanged until you choose what to do.") :
	                       featureChangeHeld ?
	                           T("menu.home.cache_mismatch_no_rollback", "Your feature setup changed, but CS could not save a rollback copy. CS is keeping the saved disk cache unchanged until it can rebuild safely.") :
	                       featureSetChanged ?
	                           T("menu.home.cache_mismatch_changed_desc", "Your feature setup changed. CS saved the previous shader cache and is building a new cache for the current setup. If you do nothing, future launches will use the new cache after compilation finishes.") :
	                           T("menu.home.cache_mismatch_prev_available", "A previous shader cache is available. Restore it if you want to go back to the earlier feature setup.");

	ImGui::TextWrapped("%s", descText);
	ImGui::Spacing();

	using MismatchKind = Util::CacheInvalidation::CacheMismatch::Kind;
	const auto& mismatches = (cacheHeld || featureChangeHeld) ? shaderCache->GetCacheMismatches() :
	                                                            shaderCache->GetPreviousCacheMismatches();
	for (const auto& mismatch : mismatches) {
		const char* detail = mismatch.detail.c_str();
		if (mismatch.kind == MismatchKind::EnabledFlip) {
			if (cacheHeld || featureChangeHeld) {
				detail = mismatch.nowPresent ?
				             T("menu.home.cache_mismatch_added", "in your setup now, but missing from the saved cache") :
				             T("menu.home.cache_mismatch_removed", "in the saved cache, but missing from your setup now");
			} else {
				detail = mismatch.nowPresent ?
				             T("menu.home.cache_mismatch_added_prev", "enabled now; previous cache had it disabled") :
				             T("menu.home.cache_mismatch_removed_prev", "disabled now; previous cache had it enabled");
			}
		}
		ImGui::BulletText("%s: %s", mismatch.feature.c_str(), detail);
	}
	ImGui::Spacing();

	const char* resolveText = cacheHeld ?
	                              T("menu.home.cache_mismatch_resolve", "Review the listed feature. If CS menu > Feature Issues is available, check it for details. Fix the feature install in your mod manager and restart to reuse the saved cache, or rebuild for the current setup if the feature was removed intentionally:") :
	                          featureChangeHeld ?
	                              T("menu.home.cache_mismatch_no_rollback_desc", "Restore is unavailable because CS could not save a rollback copy. Let compilation finish to rebuild the cache for the current setup.") :
	                              T("menu.home.cache_mismatch_restore_desc", "To go back, restore the previous cache and boot toggles, then restart:");

	ImGui::TextWrapped("%s", resolveText);
	ImGui::Spacing();

	// Every shown mismatch is an EnabledFlip (a Disable-at-Boot difference), so matching the
	// cache's enabled-state lets the next boot reuse it with no recompile. Disabled when a flip
	// is for a feature that failed to load: settings can't match a broken feature (the hover explains).
	const auto* blockingMismatch = Util::CacheInvalidation::FindMatchBlockingFeature(shaderCache->GetCacheMismatches());
	const char* blockingFeature = blockingMismatch ? blockingMismatch->feature.c_str() : nullptr;
	const bool canMatch = blockingFeature == nullptr;
	static bool s_matchApplied = false;
	static bool s_restoreFailed = false;
	// Clear the "restart to reuse" confirmation if the mismatch set changes underneath us.
	static size_t s_lastMismatchCount = 0;
	if (const size_t mismatchCount = shaderCache->GetCacheMismatches().size(); mismatchCount != s_lastMismatchCount) {
		s_matchApplied = false;
		s_restoreFailed = false;
		s_lastMismatchCount = mismatchCount;
	}

	if (!cacheHeld && !featureChangeHeld) {
		const bool isCompiling = shaderCache->IsCompiling();
		const bool restoreDisabled = !previousCacheAvailable || (featureSetChanged && !featureSetCacheBackedUp);
		if (restoreDisabled)
			ImGui::BeginDisabled();

		const bool restoreClicked = Util::Button(isCompiling ?
													 T("menu.home.cache_mismatch_cancel_restore", "Cancel Compile & Restore Previous Cache") :
													 T("menu.home.cache_mismatch_restore", "Restore Previous Cache & Restart"));
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", isCompiling ?
								  T("menu.home.cache_mismatch_cancel_restore_tooltip", "Stops the in-progress compile (discarding its progress) and swaps the previous shader cache back into use. Restart required.") :
								  T("menu.home.cache_mismatch_restore_tooltip", "Swaps the previous shader cache back into use and resets boot toggles to match it. Keeps a backup copy of compiled shaders; uses extra disk space. Restart required."));
		}
		static bool s_showCancelConfirm = false;
		if (restoreClicked) {
			if (isCompiling)
				s_showCancelConfirm = true;
			else
				s_restoreFailed = !shaderCache->RestorePreviousDiskCache();
		}

		if (restoreDisabled)
			ImGui::EndDisabled();

		ImGui::SameLine();
		const bool keepDisabled = !previousCacheAvailable || featureSetChanged;
		if (keepDisabled)
			ImGui::BeginDisabled();
		if (Util::Button(T("menu.home.cache_mismatch_keep", "Keep Current Cache")))
			shaderCache->DiscardPreviousDiskCache();
		if (auto _ttk = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", featureSetChanged ?
								  T("menu.home.cache_mismatch_keep_pending", "Available once the new cache has been committed (after the startup compile).") :
								  T("menu.home.cache_mismatch_keep_tooltip", "Deletes the previous cache and hides this notice. The current cache stays in use; going back to the earlier feature setup then needs a full recompile."));
		}
		if (keepDisabled)
			ImGui::EndDisabled();

		if (isCompiling) {
			ImGui::TextDisabled("%s", shaderCache->GetShaderStatsString().c_str());
		} else if (s_restoreFailed) {
			ImGui::TextColored(menu ? menu->GetTheme().StatusPalette.Error : ImVec4(1.0f, 0.4f, 0.4f, 1.0f),
				"%s", T("menu.home.cache_mismatch_restore_failed", "Restore failed. Check OpenShaders.log for details."));
		}

		if (s_showCancelConfirm) {
			constexpr const char* popupId = "###CancelCompileRestoreConfirm";
			const std::string popupTitle = fmt::format("{}{}", T("menu.home.cache_mismatch_cancel_restore_title", "Cancel Compile?"), popupId);
			ImGui::OpenPopup(popupId);
			ImVec2 center = ImGui::GetMainViewport()->GetCenter();
			ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
			if (Util::BeginPopupModalWithRoundedClose(popupTitle.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
				ImGui::TextWrapped("%s", T("menu.home.cache_mismatch_cancel_restore_body", "The in-progress shader compile will be stopped and its progress discarded. You'll need to recompile later if you want the new feature set."));
				ImGui::Spacing();
				if (Util::Button(T("menu.home.cache_mismatch_cancel_restore_confirm", "Cancel Compile & Restore"))) {
					s_restoreFailed = !shaderCache->RestorePreviousDiskCache();
					s_showCancelConfirm = false;
					ImGui::CloseCurrentPopup();
				}
				ImGui::SameLine();
				if (Util::Button(T("menu.home.cache_mismatch_cancel_restore_keep_compiling", "Keep Compiling"))) {
					s_showCancelConfirm = false;
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
		}
	}

	if (cacheHeld) {
		// After Match the choice is made (reuse on restart): show only the confirmation and drop
		// both buttons, so the resolved state doesn't leave Rebuild beside the reuse message.
		if (s_matchApplied) {
			ImGui::TextColored(menu ? menu->GetTheme().StatusPalette.RestartNeeded : ImVec4(0.4f, 1.0f, 0.4f, 1.0f),
				"%s", T("menu.home.cache_mismatch_matched", "Boot settings updated; restart to reuse the saved cache."));
			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();
			return;
		}

		if (!canMatch)
			ImGui::BeginDisabled();
		const bool matchClicked = Util::Button(T("menu.home.cache_mismatch_match", "Match Cache & Restart"));
		if (!canMatch)
			ImGui::EndDisabled();
		if (auto _ttm = Util::HoverTooltipWrapper()) {
			if (canMatch)
				ImGui::Text("%s", T("menu.home.cache_mismatch_match_tooltip", "Sets your Disable-at-Boot toggles to match the saved cache, so a restart reuses it with no recompile."));
			else
				ImGui::Text("%s", std::vformat(T("menu.home.cache_mismatch_match_blocked", "Unavailable: '{}' could not load, so settings can't match the cache. Check Feature Issues for details, fix the install, or rebuild."), std::make_format_args(blockingFeature)).c_str());
		}
		if (matchClicked) {
			if (auto* state = globals::state) {
				for (const auto& m : shaderCache->GetCacheMismatches()) {
					if (m.kind != MismatchKind::EnabledFlip)
						continue;
					state->SetFeatureDisabled(m.shortName, m.nowPresent);
				}
				state->Save();
				s_matchApplied = true;
			}
		}
		ImGui::SameLine();
		if (Util::Button(T("menu.home.cache_mismatch_rebuild", "Rebuild Cache for Current Features"))) {
			shaderCache->AcceptCacheRebuild();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T("menu.home.cache_mismatch_rebuild_tooltip",
								  "Discards the saved cache and recompiles all shaders for your current features. "
								  "Takes a while, but stops the every-launch recompile."));
		}
	}

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();
}

void HomePageRenderer::RenderActiveConstraintsSection()
{
	auto constraints = FeatureConstraints::GetAllActiveConstraints();
	if (constraints.empty()) {
		return;  // Don't show section if there are no active constraints
	}

	ImGui::Spacing();

	// Use warning color for the header to draw attention
	ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
	bool headerOpen = ImGui::CollapsingHeader(T("menu.home.active_constraints", "Active Setting Constraints"), ImGuiTreeNodeFlags_None);
	ImGui::PopStyleColor();

	if (headerOpen) {
		ImGui::TextWrapped("%s", T("menu.home.constraints_desc", "Some settings are constrained by other features. Hover over rows for details."));

		ImGui::Spacing();

		// Prepare data for table
		struct ConstraintRow
		{
			std::string setting;
			std::string forcedTo;
			std::string constrainedBy;
			std::string firstSourceShortName;  // For "navigate to feature" on click
			std::string tooltip;
		};

		std::vector<ConstraintRow> rows;
		for (const auto& [settingId, result] : constraints) {
			ConstraintRow row;
			row.setting = std::format("{}.{}", settingId.featureShortName, settingId.settingPath);
			row.forcedTo = FeatureConstraints::FormatConstraintValue(result.forcedValue);
			for (size_t i = 0; i < result.sources.size(); ++i) {
				if (i > 0)
					row.constrainedBy += ", ";
				row.constrainedBy += result.sources[i].featureName;
			}
			if (!result.sources.empty()) {
				row.firstSourceShortName = result.sources[0].featureShortName;
			}
			// Build tooltip
			for (const auto& src : result.sources) {
				if (!row.tooltip.empty())
					row.tooltip += "\n";
				row.tooltip += std::format("{}: {}", src.featureName, src.reason);
				if (src.recommendDisableAtBoot) {
					row.tooltip += std::string("\n") + T("menu.home.consider_disabling_at_boot", "Consider disabling at boot.");
				}
			}
			rows.push_back(row);
		}

		// Define headers
		std::vector<std::string> headers = { T("menu.home.constraint_header_setting", "Setting"), T("menu.home.constraint_header_forced_to", "Forced To"), T("menu.home.constraint_header_constrained_by", "Constrained By") };

		// Custom sorts (string comparators for each column)
		std::vector<std::function<bool(const ConstraintRow&, const ConstraintRow&, bool)>> customSorts = {
			[](const ConstraintRow& a, const ConstraintRow& b, bool asc) { return Util::StringSortComparator(a.setting, b.setting, asc); },
			[](const ConstraintRow& a, const ConstraintRow& b, bool asc) { return Util::StringSortComparator(a.forcedTo, b.forcedTo, asc); },
			[](const ConstraintRow& a, const ConstraintRow& b, bool asc) { return Util::StringSortComparator(a.constrainedBy, b.constrainedBy, asc); }
		};

		// Cell render -- column 2 ("Constrained By") is clickable to navigate
		// to the first source feature's settings page.
		auto cellRender = [](int rowIdx, int colIdx, const ConstraintRow& row) {
			if (colIdx == 0) {
				Util::RenderTableCell(row.setting, "", "", nullptr, ImVec4(1, 1, 1, 1), true, Util::Colors::GetWarning());
			} else if (colIdx == 1) {
				Util::RenderTableCell(row.forcedTo, "", "", nullptr, ImVec4(1, 1, 1, 1), true);
			} else if (colIdx == 2) {
				if (!row.firstSourceShortName.empty()) {
					if (ImGui::Selectable(std::format("{}##nav{}", row.constrainedBy, rowIdx).c_str())) {
						if (auto* menu = Menu::GetSingleton()) {
							menu->SelectFeatureMenu(row.firstSourceShortName);
						}
					}
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("%s", I18n::GetSingleton()->Format("menu.home.click_to_navigate",
																  { { "feature", row.constrainedBy } },
																  "Click to navigate to {feature}")
											  .c_str());
						if (!row.tooltip.empty()) {
							ImGui::Separator();
							ImGui::Text("%s", row.tooltip.c_str());
						}
					}
				} else {
					Util::RenderTableCell(row.constrainedBy, "", row.tooltip, nullptr, ImVec4(1, 1, 1, 1), true);
				}
			}
		};

		// Render table
		Util::ShowSortedStringTableCustom<ConstraintRow>(
			"ConstraintsTable",
			headers,
			rows,
			0,     // sortColumn
			true,  // ascending
			customSorts,
			cellRender);
	}

	ImGui::Spacing();
}

void HomePageRenderer::RenderFirstTimeSetupDialog()
{
	if (!ShouldShowFirstTimeSetup()) {
		return;
	}

	// Block input to the game and make cursor visible - input blocking is handled by ShouldSwallowInput()
	auto& io = ImGui::GetIO();
	io.WantCaptureMouse = true;
	io.WantCaptureKeyboard = true;
	io.MouseDrawCursor = true;  // Show ImGui cursor

	float uiScale = Util::GetUIScale();
	ImVec2 center = ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
	ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSizeConstraints(ImVec2(DIALOG_MIN_WIDTH * uiScale, 0), ImVec2(DIALOG_MAX_WIDTH * uiScale, FLT_MAX));
	// Keep the dialog on top, but not while a popup (the language combo) is open: focusing the parent closes it
	if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
		ImGui::SetNextWindowFocus();

	ImGuiWindowFlags flags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
	                         ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
	                         ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize;

	if (!ImGui::Begin("##FirstTimeSetup", nullptr, flags)) {
		ImGui::End();
		return;
	}

	ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, ImGui::GetColorU32(IM_COL32(0, 0, 0, MODAL_OVERLAY_ALPHA)));

	auto menu = Menu::GetSingleton();

	// Render CS logo as background watermark with proper aspect ratio
	if (menu && Util::IconLoader::GetIcons().logo.texture) {
		ImVec2 windowPos = ImGui::GetWindowPos();
		ImVec2 windowSize = ImGui::GetWindowSize();

		// Get the original texture size to maintain aspect ratio
		ImVec2 textureSize = Util::IconLoader::GetIcons().logo.size;
		float aspectRatio = textureSize.x / textureSize.y;

		// Set desired height and calculate width to maintain aspect ratio
		float logoHeight = LOGO_WATERMARK_HEIGHT * uiScale;
		float logoWidth = logoHeight * aspectRatio;

		ImVec2 logoMin(windowPos.x + (windowSize.x - logoWidth) * 0.5f,
			windowPos.y + (windowSize.y - logoHeight) * 0.5f);
		ImVec2 logoMax(logoMin.x + logoWidth, logoMin.y + logoHeight);

		// Determine watermark color based on monochrome logo setting
		ImU32 watermarkColor;
		if (menu->GetSettings().Theme.UseMonochromeLogo) {
			ImVec4 textColor = menu->GetSettings().Theme.Palette.Text;
			textColor.w = 0.24f;  // Low alpha for watermark effect
			watermarkColor = ImGui::GetColorU32(textColor);
		} else {
			watermarkColor = ImGui::GetColorU32(IM_COL32(255, 255, 255, 60));
		}

		// Render as subtle watermark background
		ImGui::GetWindowDrawList()->AddImage(Util::IconLoader::GetIcons().logo.texture, logoMin, logoMax,
			ImVec2(0, 0), ImVec2(1, 1), watermarkColor);
	}

	// Center all content
	float windowWidth = ImGui::GetWindowWidth();
	auto centerText = [windowWidth](const char* text) {
		ImGui::SetCursorPosX((windowWidth - ImGui::CalcTextSize(text).x) * 0.5f);
	};
	auto centerWidth = [windowWidth](float width) {
		ImGui::SetCursorPosX((windowWidth - width) * 0.5f);
	};

	// Language first, so the rest of the dialog is read in the chosen language
	ImGui::SetNextItemWidth(LANGUAGE_COMBO_WIDTH * uiScale);
	centerWidth(LANGUAGE_COMBO_WIDTH * uiScale);
	SettingsTabRenderer::RenderLanguageCombo("##SetupLanguage");
	// An open combo owns the arrow keys, so a running hotkey capture would take the next one as the hotkey
	if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
		menu->settingToggleKey = false;

	ImGui::Spacing();

	// Description - centered
	{
		MenuFonts::ImFontGuard heading(MenuFonts::GetSectionHeadingFont());
		const char* description = T("menu.setup.choose_hotkey", "Click the key below to choose a menu hotkey:");
		centerText(description);
		ImGui::Text("%s", description);
	}

	// Hotkey selection - clickable hotkey text
	// Show current toggle key and allow user to change it by clicking on it
	auto& themeSettings = menu->GetTheme();
	bool isCapturing = menu->settingToggleKey;

	// Increase font size for hotkey text - bigger when capturing
	ImGui::SetWindowFontScale(isCapturing ? HOTKEY_TEXT_SCALE_CAPTURING : HOTKEY_TEXT_SCALE);

	// Format hotkey with brackets to make it look like a button
	const std::string toggleKeyName = Util::Input::KeyIdToString(menu->GetSettings().ToggleKey);
	std::string hotkeyStr;
	if (isCapturing) {
		hotkeyStr = "[ ... ]";
	} else {
		hotkeyStr = "[ " + toggleKeyName + " ]";
	}

	ImVec2 hotkeyTextSize = ImGui::CalcTextSize(hotkeyStr.c_str());

	centerWidth(hotkeyTextSize.x);
	ImVec2 buttonPos = ImGui::GetCursorScreenPos();

	// Create invisible button for hover detection and clicking
	ImGui::PushID("HotkeyButton");
	bool clicked = ImGui::InvisibleButton("##HotkeyClick", hotkeyTextSize);
	bool hovered = ImGui::IsItemHovered();
	ImGui::PopID();

	// Set cursor position back for text rendering
	ImGui::SetCursorScreenPos(buttonPos);

	// Choose color based on state
	ImVec4 hotkeyColor;
	if (isCapturing) {
		// Pulsing effect using theme's hotkey color
		hotkeyColor = Util::GetPulsingColor(themeSettings.StatusPalette.CurrentHotkey);
	} else if (hovered) {
		hotkeyColor = ImVec4(themeSettings.StatusPalette.CurrentHotkey.x * HOTKEY_HOVER_DIM_FACTOR,
			themeSettings.StatusPalette.CurrentHotkey.y * HOTKEY_HOVER_DIM_FACTOR,
			themeSettings.StatusPalette.CurrentHotkey.z * HOTKEY_HOVER_DIM_FACTOR,
			themeSettings.StatusPalette.CurrentHotkey.w);
	} else {
		hotkeyColor = themeSettings.StatusPalette.CurrentHotkey;
	}

	ImGui::TextColored(hotkeyColor, "%s", hotkeyStr.c_str());

	ImGui::SetWindowFontScale(1.0f);

	// Handle click to start hotkey capture
	if (clicked && !isCapturing) {
		// Prevent starting capture if this click was caused by Enter key
		// (keyboard nav), so a reflexive Enter press doesn't enter capture mode.
		if (!ImGui::IsKeyPressed(ImGuiKey_Enter))
			menu->settingToggleKey = true;
	}

	// Show hotkey capture message when in capture mode
	if (isCapturing) {
		const char* pressKeyText = T("menu.setup.press_any_key", "Press a key to bind it or Esc to cancel.");
		centerText(pressKeyText);
		ImGui::TextDisabled("%s", pressKeyText);
	}

	// CS Editor hotkey status — updates live as user picks keys
	if (!isCapturing) {
		auto& csEditorKey = menu->GetSettings().CSEditorToggleKey;
		if (csEditorKey.empty()) {
			const char* warnText = T("menu.setup.cs_editor_unbound", "OS Editor hotkey unbound - chosen key uses Shift");
			centerText(warnText);
			Util::Text::Warning("%s", warnText);
		} else {
			std::string infoStr = I18n::GetSingleton()->Format("menu.setup.cs_editor_will_be",
				{ { "key", Util::Input::KeyIdToString(csEditorKey) } },
				"OS Editor hotkey will be: {key}");
			centerText(infoStr.c_str());
			ImGui::TextDisabled("%s", infoStr.c_str());
		}
	}

	ImGui::Spacing();

	const char* laterText = T("menu.setup.change_later", "You can change this later in General > Keybindings.");
	centerText(laterText);
	ImGui::Text("%s", laterText);

	if (!isCapturing && !menu->GetSettings().ToggleKey.empty()) {
		ImGui::Spacing();

		// Help text with breathing animation
		const std::string helpText = I18n::GetSingleton()->Format("menu.setup.press_hotkey_to_continue",
			{ { "key", toggleKeyName } },
			"Press Esc or {key} to continue");

		const float availableWidth = windowWidth - 2.0f * ImGui::GetStyle().WindowPadding.x;
		const float textWidth = ImGui::CalcTextSize(helpText.c_str()).x;
		ImGui::SetWindowFontScale(std::min(HELP_TEXT_SCALE, availableWidth / std::max(textWidth, 1.0f)));
		centerText(helpText.c_str());
		Util::DrawBreathingText(helpText.c_str(), themeSettings.StatusPalette.InfoColor);

		ImGui::SetWindowFontScale(1.0f);
	}

	ImGui::End();
}

bool HomePageRenderer::ShouldShowFirstTimeSetup()
{
	// Never show first-time setup in VR mode
	if (globals::game::isVR) {
		return false;
	}

	// Check if already completed this session
	if (isFirstTimeSetupShown) {
		return false;
	}

	// Check if first-time setup has been completed using the Menu settings
	auto menu = Menu::GetSingleton();
	return !menu->GetSettings().FirstTimeSetupCompleted;
}

void HomePageRenderer::MarkFirstTimeSetupComplete()
{
	// Set the flag in the Menu settings
	auto menu = Menu::GetSingleton();
	menu->GetSettings().FirstTimeSetupCompleted = true;
	// Ensure we are not capturing a hotkey when closing the dialog
	menu->settingToggleKey = false;

	// Saved at once so the welcome screen cannot return, with the hotkeys and language it sets.
	// Forced: the user confirmed each value here, even one equal to the loaded (e.g. auto-detected) value
	constexpr std::array<std::string_view, 4> setupSettings{ "/Menu/FirstTimeSetupCompleted", "/Menu/ToggleKey", "/Menu/CSEditorToggleKey", "/General/Language" };
	if (!globals::state->SaveCoreSettings(setupSettings, true)) {
		logger::warn("First-time setup: could not save the setup settings; they stay unsaved until the next settings save");
		globals::state->CheckCoreSettingsChanged();  // flags them as unsaved so a manual save retries
	}

	isFirstTimeSetupShown = true;
}
