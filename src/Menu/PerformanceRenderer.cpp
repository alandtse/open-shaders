#include "PerformanceRenderer.h"

#include <algorithm>
#include <exception>
#include <functional>
#include <imgui.h>
#include <vector>

#include "Feature.h"
#include "Features/PerformanceOverlay.h"
#include "Features/PerformanceOverlay/ABTesting/ABTesting.h"
#include "Fonts.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "MenuIcons.h"
#include "Profiler.h"
#include "ProfilingRenderer.h"
#include "State.h"
#include "Utils/Input.h"
#include "Utils/UI.h"
#include "Utils/UIAnim.h"

#define I18N_KEY_PREFIX "menu.performance."

namespace
{
	constexpr float kProfileCardMinimumWidth = 240.0f;
	constexpr float kProfileCardHeight = 144.0f;
	constexpr float kProfileCardBorderThickness = 2.0f;

	int FindActiveProfile()
	{
		constexpr Feature::PerfProfile profiles[] = { Feature::PerfProfile::Performance, Feature::PerfProfile::Balanced, Feature::PerfProfile::Quality };
		for (int index = 0; index < IM_ARRAYSIZE(profiles); ++index) {
			const bool matches = std::ranges::all_of(Feature::GetFeatureList(), [&](auto* feature) {
				return !feature->loaded || (!globals::game::isVR && feature->PerformanceSectionRequiresVR()) ||
				       feature->GetPerformanceSectionLabel().empty() || feature->MatchesPerformanceProfile(profiles[index]);
			});
			if (matches)
				return index;
		}
		return -1;
	}
}

const char* PerformanceRenderer::GetCurrentProfileName()
{
	switch (FindActiveProfile()) {
	case 0:
		return T(TKEY("profile_performance"), "Performance");
	case 1:
		return T(TKEY("profile_balanced"), "Balanced");
	case 2:
		return T(TKEY("profile_quality"), "Quality");
	default:
		return T(TKEY("profile_custom"), "(Custom)");
	}
}

// Shared by DrawSectionHeader and DrawSubsectionLink for a consistent link + tooltip.
static void DrawFeatureLink(const char* label, Feature* feature, const char* sectionAnchor = "")
{
	if (ImGui::TextLink(label)) {
		if (auto* menu = Menu::GetSingleton())
			menu->SelectFeatureMenu(feature->GetShortName(), sectionAnchor);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("open_feature_tooltip"), "Open this feature's full settings panel"));
}

// Section header: the feature name as a jump link to its panel, or a plain
// SeparatorText for the host (a link there would navigate to this very page).
// Draws no trailing divider of its own -- the caller closes out each section
// with a separator AFTER its content, so dividers read as "end of this
// feature's block" rather than appearing to split the link from its own body.
static void DrawSectionHeader(Feature* feature, bool linkable)
{
	const std::string label = feature->GetPerformanceSectionLabel();
	if (label.empty())
		return;
	if (!linkable) {
		ImGui::SeparatorText(label.c_str());
		return;
	}
	DrawFeatureLink(label.c_str(), feature);
}

void PerformanceRenderer::DrawSubsectionLink(const char* label, Feature* feature, const char* sectionAnchor)
{
	// Indent BEFORE drawing the link, not after -- otherwise only content following
	// the link (often nothing) ends up indented, and the link itself, the one thing
	// meant to visually nest, stays flush with the top-level section header above it.
	ImGui::Indent();
	DrawFeatureLink(label, feature, sectionAnchor);
}

// Draws a compact Performance/Balanced/Quality override row for one feature.
static void DrawProfileButtonRow(const Feature::PerfProfile (&profiles)[3], const char* const (&labels)[3],
	const char* const (&tooltips)[3], int activeIdx, const std::function<void(Feature::PerfProfile)>& apply)
{
	for (int i = 0; i < IM_ARRAYSIZE(profiles); ++i) {
		if (i > 0)
			ImGui::SameLine();
		const bool active = i == activeIdx;
		if (active)
			ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
		if (Util::Button(labels[i]))
			apply(profiles[i]);
		if (active)
			ImGui::PopStyleColor();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", tooltips[i]);
	}
	if (activeIdx < 0) {
		ImGui::SameLine();
		ImGui::TextDisabled("%s", T(TKEY("profile_custom"), "(Custom)"));
	}
}

static bool DrawProfileCard(const char* title, const char* description, bool selected, const ImVec4& accentColor)
{
	const float scale = Util::GetUIScale();
	const float padding = ThemeManager::Constants::BUTTON_PADDING * scale;
	const ImVec2 cardMin = ImGui::GetCursorScreenPos();
	const ImVec2 cardSize(ImGui::GetContentRegionAvail().x, kProfileCardHeight * scale);
	const bool pressed = ImGui::InvisibleButton("##ProfileCard", cardSize, ImGuiButtonFlags_EnableNav);
	const bool hovered = ImGui::IsItemHovered();
	const bool held = ImGui::IsItemActive();
	const ImVec2 cardMax = ImGui::GetItemRectMax();

	ImVec4 backgroundColor = ImGui::GetStyleColorVec4(selected ? ImGuiCol_Button : ImGuiCol_FrameBg);
	if (hovered)
		backgroundColor = ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered);
	if (held)
		backgroundColor = ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive);

	auto* drawList = ImGui::GetWindowDrawList();
	const float rounding = ImGui::GetStyle().FrameRounding;
	drawList->AddRectFilled(cardMin, cardMax, ImGui::GetColorU32(backgroundColor), rounding);
	drawList->AddRect(cardMin, cardMax,
		ImGui::GetColorU32(selected ? accentColor : ImGui::GetStyleColorVec4(ImGuiCol_Border)),
		rounding, 0, (selected ? kProfileCardBorderThickness : ThemeManager::Constants::CONTROL_OUTLINE_WIDTH) * scale);

	drawList->PushClipRect(cardMin, cardMax, true);
	float titleFontSize = ImGui::GetFontSize();
	{
		MenuFonts::FontRoleGuard titleFont(Menu::FontRole::Subheading);
		titleFontSize = ImGui::GetFontSize();
		drawList->AddText(ImGui::GetFont(), titleFontSize, ImVec2(cardMin.x + padding, cardMin.y + padding),
			ImGui::GetColorU32(ImGuiCol_Text), title);
	}
	{
		MenuFonts::FontRoleGuard descriptionFont(Menu::FontRole::Subtext);
		const ImVec2 descriptionPosition(
			cardMin.x + padding,
			cardMin.y + padding + titleFontSize + ThemeManager::Constants::BUTTON_SPACING * scale);
		drawList->AddText(ImGui::GetFont(), ImGui::GetFontSize(), descriptionPosition,
			ImGui::GetColorU32(ImGuiCol_TextDisabled), description, nullptr, cardSize.x - padding * 2.0f);
	}

	if (selected) {
		MenuFonts::FontRoleGuard statusFont(Menu::FontRole::Subtext);
		drawList->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
			ImVec2(cardMin.x + padding, cardMax.y - padding - ImGui::GetFontSize()),
			ImGui::GetColorU32(accentColor), T(TKEY("profile_selected"), "Selected"));
	}
	drawList->PopClipRect();

	if (hovered)
		ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
	return pressed;
}

// Queues a comparison of the current settings against each preset; an empty short name applies the preset to every feature.
static void DrawQueuePresetsButton(const std::string& featureShortName, bool compact)
{
	auto* manager = ABTestingManager::GetSingleton();
	ImGui::BeginDisabled(manager->IsEnabled());
	const char* label = T(TKEY("benchmark_presets"), "Queue preset comparisons");
	if (compact ? ImGui::SmallButton(label) : ImGui::Button(label)) {
		std::string error;
		if (!manager->QueueProfiles(featureShortName, &error))
			logger::warn("[A/B] {}", error);
	}
	ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("benchmark_presets_tooltip"),
							  "Queues the Performance, Balanced and Quality presets as three alternatives, measured one after another (Benchmark tab). Presets that change restart-gated settings are not added; the Benchmark tab says which."));
}

static void DrawGlobalProfileChooser(const Feature::PerfProfile (&profiles)[3], const char* const (&labels)[3],
	const char* const (&descriptions)[3], int activeIdx)
{
	const auto& theme = Menu::GetSingleton()->GetTheme();
	const float minimumCardWidth = kProfileCardMinimumWidth * Util::GetUIScale();
	const float minimumColumnWidth = minimumCardWidth + ImGui::GetStyle().CellPadding.x * 2.0f;
	const int columnCount = std::clamp(
		static_cast<int>(ImGui::GetContentRegionAvail().x / minimumColumnWidth),
		1,
		IM_ARRAYSIZE(profiles));
	if (ImGui::BeginTable("##GlobalPerformanceProfiles", columnCount,
			ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_PadOuterX | ImGuiTableFlags_NoSavedSettings)) {
		for (int i = 0; i < IM_ARRAYSIZE(profiles); ++i) {
			ImGui::TableNextColumn();
			ImGui::PushID(i);
			if (DrawProfileCard(labels[i], descriptions[i], i == activeIdx, theme.StatusPalette.InfoColor)) {
				State::SettingsLayerGuard settingsLayerGuard;
				Feature::ApplyPerformanceProfileToAll(profiles[i]);
			}
			ImGui::PopID();
		}
		ImGui::EndTable();
	}

	if (activeIdx < 0) {
		ImGui::TextColored(theme.StatusPalette.Warning, "%s %s",
			T(TKEY("profiles_label"), "Profile:"), T(TKEY("profile_custom"), "(Custom)"));
	}
}

static void RenderPresets(Feature* host)
{
	{
		MenuFonts::FontRoleGuard headingFont(Menu::FontRole::Heading);
		ImGui::TextUnformatted(T(TKEY("choose_preset"), "Choose a Performance Preset"));
	}
	ImGui::Spacing();
	ImGui::TextWrapped("%s", T(TKEY("intro"),
								 "Performance settings from across all features, gathered in one place. "
								 "Each section is the same control shown in that feature's own panel; "
								 "changes here take effect there too. Settings that need a restart take "
								 "effect at the next game launch."));
	ImGui::Spacing();

	// VR-only sections are skipped everywhere below (PerformanceSectionRequiresVR), and a
	// feature needs a non-empty section label to opt in at all -- else it'd get an empty node.
	std::vector<Feature*> ordered;
	for (Feature* feature : Feature::GetFeatureList())
		if (feature->loaded && (globals::game::isVR || !feature->PerformanceSectionRequiresVR()) &&
			!feature->GetPerformanceSectionLabel().empty())
			ordered.push_back(feature);
	// stable_sort keeps registration order among equal ranks (e.g. the default 1000) deterministic.
	std::stable_sort(ordered.begin(), ordered.end(),
		[](const Feature* a, const Feature* b) { return a->GetPerformanceOrder() < b->GetPerformanceOrder(); });

	// The active profile is the one every feature's settings currently match (else Custom).
	const Feature::PerfProfile profiles[3] = {
		Feature::PerfProfile::Performance, Feature::PerfProfile::Balanced, Feature::PerfProfile::Quality
	};
	const int activeIdx = FindActiveProfile();

	const char* labels[3] = {
		T(TKEY("profile_performance"), "Performance"),
		T(TKEY("profile_balanced"), "Balanced"),
		T(TKEY("profile_quality"), "Quality")
	};
	// Foveation/reprojection tooltips only apply in VR. All three set Upscaling's
	// restart-gated qualityMode, so every tooltip carries that caveat, not just Quality's.
	const char* tooltips[3] = {
		globals::game::isVR ? T(TKEY("profile_performance_tooltip"), "Lowest render resolution; foveation and reprojection on. Fastest. Some changes apply on restart.") : T(TKEY("profile_performance_tooltip_flat"), "Lowest render resolution. Fastest. Some changes apply on restart."),
		globals::game::isVR ? T(TKEY("profile_balanced_tooltip"), "Mid render resolution; reprojection on. Some changes apply on restart.") : T(TKEY("profile_balanced_tooltip_flat"), "Mid render resolution. Some changes apply on restart."),
		globals::game::isVR ? T(TKEY("profile_quality_tooltip"), "Higher render resolution; reprojection off for max fidelity. Some changes apply on restart.") : T(TKEY("profile_quality_tooltip_flat"), "Higher render resolution for max fidelity. Some changes apply on restart.")
	};
	DrawGlobalProfileChooser(profiles, labels, tooltips, activeIdx);
	DrawQueuePresetsButton("", false);

	// Generic per-section tooltips: unlike the global row above, a section's row can't
	// claim specifics (render resolution, foveation) that only apply to SOME features.
	const char* sectionTooltips[3] = {
		T(TKEY("profile_performance_section_tooltip"), "Apply this section's Performance-tier settings only."),
		T(TKEY("profile_balanced_section_tooltip"), "Apply this section's Balanced-tier settings only."),
		T(TKEY("profile_quality_section_tooltip"), "Apply this section's Quality-tier settings only.")
	};

	// Surface the restart need here, not just inside each feature's collapsed section --
	// otherwise clicking a preset with a restart-gated field looks like it did nothing.
	bool anyPendingRestart = false;
	for (Feature* f : ordered)
		if (f->HasAnyPendingRestart()) {
			anyPendingRestart = true;
			break;
		}
	if (anyPendingRestart)
		Util::Text::RestartNeeded("%s", T(TKEY("pending_restart_banner"), "Some changes below need a restart to take effect."));

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();
	{
		MenuFonts::FontRoleGuard headingFont(Menu::FontRole::Heading);
		ImGui::TextUnformatted(T(TKEY("fine_tune_features"), "Fine-Tune Individual Features"));
	}
	ImGui::TextWrapped("%s", T(TKEY("fine_tune_features_description"),
								 "Override the selected preset for one feature without changing the others."));
	ImGui::Spacing();

	// Drawn in perf-impact order (GetPerformanceOrder), set up in `ordered` above.
	for (Feature* feature : ordered) {
		ImGui::PushID(feature);
		DrawSectionHeader(feature, feature != host);
		// Uniform, actionable preset row for every section: applies the profile to just
		// THIS feature, unlike the global broadcast row above.
		int featureActiveIdx = -1;
		for (int i = 0; i < IM_ARRAYSIZE(profiles) && featureActiveIdx < 0; ++i)
			if (feature->MatchesPerformanceProfile(profiles[i]))
				featureActiveIdx = i;
		// A feature can override GetProfilePreviewText to show what its click would actually
		// change (e.g. multiple interacting foveation levers); falls back to the generic text.
		std::string previewText[3];
		const char* featureTooltips[3];
		for (int i = 0; i < IM_ARRAYSIZE(profiles); ++i) {
			previewText[i] = feature->GetProfilePreviewText(profiles[i]);
			featureTooltips[i] = previewText[i].empty() ? sectionTooltips[i] : previewText[i].c_str();
		}
		DrawProfileButtonRow(profiles, labels, featureTooltips, featureActiveIdx,
			[feature](Feature::PerfProfile p) {
				State::SettingsLayerGuard settingsLayerGuard;
				feature->ApplyPerformanceProfile(p);
			});
		DrawQueuePresetsButton(feature->GetShortName(), true);
		// Feature overrides stay visible beneath the global chooser.
		// Only raw sliders/knobs collapse into Advanced below.
		try {
			feature->DrawPerformancePresets();
		} catch (const std::exception& e) {
			logger::error("PerformanceRenderer: {} presets threw: {}", feature->GetShortName(), e.what());
			Util::Text::WrappedError("%s: draw error (%s)", feature->GetDisplayName().c_str(), e.what());
		} catch (...) {
			logger::error("PerformanceRenderer: {} presets threw (unknown)", feature->GetShortName());
			Util::Text::WrappedError("%s: draw error (unknown)", feature->GetDisplayName().c_str());
		}
		// Collapsed by default: for verifying what a preset changed or fine-tuning past it.
		if (ImGui::TreeNodeEx(T(TKEY("section_advanced"), "Advanced"), ImGuiTreeNodeFlags_None)) {
			// Isolate each feature's draw so one throwing hook can't blank the rest of the page.
			// Logged, not just shown inline, so a reported red box is diagnosable from the log.
			try {
				feature->DrawPerformanceSettings();
			} catch (const std::exception& e) {
				logger::error("PerformanceRenderer: {} threw: {}", feature->GetShortName(), e.what());
				Util::Text::WrappedError("%s: draw error (%s)", feature->GetDisplayName().c_str(), e.what());
			} catch (...) {
				logger::error("PerformanceRenderer: {} threw (unknown)", feature->GetShortName());
				Util::Text::WrappedError("%s: draw error (unknown)", feature->GetDisplayName().c_str());
			}
			ImGui::TreePop();
		}
		ImGui::PopID();
		// Closes out this feature's block, not the header above -- keeps the divider
		// meaning consistent ("end of a section") no matter how much content it drew.
		ImGui::Separator();
		ImGui::Spacing();
	}
}

namespace
{
	/** @brief The Performance page's panels, one card each. */
	enum class Panel : std::uint8_t
	{
		Presets,
		Benchmark,
		Overlay,
		PassTimings,
		VideoMemory,
		Count
	};
	constexpr size_t kPanelCount = static_cast<size_t>(Panel::Count);
	constexpr float kPanelCardMinimumFontWidth = 12.0f;
	constexpr int kMinimumCardColumns = 2;
	constexpr int kTwoRowCardColumns = static_cast<int>(kPanelCount + 1) / 2;
	/** Approach speed per second of the Pass Timings card's totals (Util::Anim::Approach). */
	constexpr float kTimingSmoothRate = 4.0f;

	Panel selectedPanel = Panel::Presets;

	/** @brief Selects the panel named by a section link or by a requested tab label. */
	void ApplyPanelRequests()
	{
		auto& menu = *globals::menu;
		const std::array<std::vector<const char*>, kPanelCount> names{ {
			{ T(TKEY("tab_presets"), "Presets") },
			{ "BenchmarkTab", T(TKEY("tab_benchmark"), "Benchmark") },
			{ T(TKEY("tab_overlay"), "Overlay"), T("menu.profiling.overlay_tab", "Performance Overlay") },
			{ T("menu.features.profiling", "Profiling"), T("menu.profiling.timings_tab", "Pass Timings") },
			{ T(TKEY("tab_video_memory"), "VRAM") },
		} };
		for (size_t i = 0; i < kPanelCount; ++i)
			for (const char* name : names[i])
				if (menu.ConsumeTabRequest(name))
					selectedPanel = static_cast<Panel>(i);
		if (menu.ConsumeSectionAnchor("performance-presets"))
			selectedPanel = Panel::Presets;
		if (menu.ConsumeSectionAnchor("profiling"))
			selectedPanel = Panel::PassTimings;
	}

	/** @brief Marks a card that needs the Performance Overlay feature, with the reason it is not loaded. */
	void DescribeUnloadedOverlay(Util::OptionCardContent& a_card)
	{
		const auto& palette = globals::menu->GetTheme().StatusPalette;
		auto& overlay = globals::features::performanceOverlay;
		a_card.unavailable = true;
		if (globals::state->IsFeatureDisabled(overlay.GetShortName())) {
			a_card.status = T("menu.profiling.overlay_disabled_at_boot", "Disabled at boot");
			a_card.statusColor = palette.Disable;
		} else if (overlay.installed) {
			a_card.status = T("menu.profiling.overlay_restart", "Restart to enable");
			a_card.statusColor = palette.RestartNeeded;
		} else {
			a_card.status = T("menu.profiling.overlay_not_installed", "Not installed");
			a_card.statusColor = palette.Disable;
		}
	}

	/** @brief Draws a status card per panel and applies the clicks on them. */
	void DrawPanelCards()
	{
		const auto& palette = globals::menu->GetTheme().StatusPalette;
		auto& overlay = globals::features::performanceOverlay;
		auto& profiler = *globals::profiler;
		auto* benchmark = ABTestingManager::GetSingleton();
		std::array<Util::OptionCardContent, kPanelCount> cards{};

		auto& presetsCard = cards[static_cast<size_t>(Panel::Presets)];
		presetsCard.icon = ICON_TI_ADJUSTMENTS_HORIZONTAL;
		presetsCard.title = T(TKEY("tab_presets"), "Presets");
		presetsCard.description = T(TKEY("presets_blurb"), "Performance, balanced and quality settings across features.");
		presetsCard.status = PerformanceRenderer::GetCurrentProfileName();
		presetsCard.statusColor = palette.InfoColor;

		auto& benchmarkCard = cards[static_cast<size_t>(Panel::Benchmark)];
		benchmarkCard.icon = ICON_TI_FLASK;
		benchmarkCard.title = T(TKEY("tab_benchmark"), "Benchmark");
		benchmarkCard.description = T(TKEY("tab_benchmark_tooltip"), "Measures what a change costs on your scene.");
		const size_t queued = benchmark->GetQueue().size();
		const std::string queuedStatus = std::vformat(T(TKEY("benchmark_queued"), "{} queued"), std::make_format_args(queued));
		if (benchmark->IsEnabled()) {
			benchmarkCard.status = T(TKEY("benchmark_running"), "Running");
			benchmarkCard.statusColor = palette.SuccessColor;
			if (queued > 0) {
				benchmarkCard.status2 = queuedStatus.c_str();
				benchmarkCard.status2Color = palette.InfoColor;
			}
		} else {
			benchmarkCard.status = queuedStatus.c_str();
			benchmarkCard.statusColor = queued > 0 ? palette.InfoColor : palette.Disable;
		}

		auto& overlayCard = cards[static_cast<size_t>(Panel::Overlay)];
		overlayCard.icon = ICON_TI_EYE;
		overlayCard.title = T("menu.profiling.overlay_tab", "Performance Overlay");
		overlayCard.description = T("menu.profiling.overlay_blurb", "FPS, frame time graphs, draw calls, VRAM and A/B testing in an in-game window.");
		std::string overlayAction;
		if (!overlay.loaded) {
			DescribeUnloadedOverlay(overlayCard);
		} else {
			const bool on = overlay.IsOverlayVisible();
			const auto hotkey = Util::Input::KeyIdToString(globals::menu->GetSettings().OverlayToggleKey);
			overlayAction = std::vformat(on ? T("menu.profiling.overlay_turn_off", "Turn off ({})") : T("menu.profiling.overlay_turn_on", "Turn on ({})"), std::make_format_args(hotkey));
			overlayCard.status = on ? T("menu.profiling.overlay_showing", "Showing") : T("menu.profiling.overlay_off", "Off");
			overlayCard.statusColor = on ? palette.SuccessColor : palette.Disable;
			overlayCard.cornerIcon = ICON_TI_POWER;
			overlayCard.cornerActive = on;
			overlayCard.cornerTooltip = overlayAction.c_str();
		}

		auto& timingsCard = cards[static_cast<size_t>(Panel::PassTimings)];
		timingsCard.icon = ICON_TI_CLOCK;
		timingsCard.title = T("menu.profiling.timings_tab", "Pass Timings");
		timingsCard.description = T("menu.profiling.timings_blurb", "GPU and CPU time of every {brand} render pass.");
		std::string timingsGpu;
		std::string timingsCpu;
		if (!profiler.IsUserEnabled()) {
			timingsCard.status = T("menu.profiling.disabled", "Profiling is disabled");
			timingsCard.statusColor = palette.Disable;
		} else if (benchmark->IsEnabled()) {
			// No capture request here: timestamp queries would add cost to both measured variants
			timingsCard.status = T(TKEY("timings_paused"), "Paused during benchmark");
			timingsCard.statusColor = palette.Disable;
		} else {
			// Timed while the page is open, whichever panel is shown, so this card stays current
			profiler.RequestCapture(Profiler::CaptureMode::Both);
			if (profiler.GetResults().empty()) {
				timingsCard.status = T("menu.profiling.timings_no_data", "No data yet (enter the game world)");
				timingsCard.statusColor = palette.Disable;
			} else {
				const float gpuSmooth = Util::Anim::Approach(ImGui::GetID("##TimingsGpu"), profiler.GetTotalTimeMs(), kTimingSmoothRate);
				const float cpuSmooth = Util::Anim::Approach(ImGui::GetID("##TimingsCpu"), profiler.GetCpuTotalTimeMs(), kTimingSmoothRate);
				const auto gpuMs = std::format("{:.1f}", gpuSmooth);
				const auto cpuMs = std::format("{:.1f}", cpuSmooth);
				timingsGpu = std::vformat(T("menu.profiling.timings_gpu_total", "{} ms GPU"), std::make_format_args(gpuMs));
				timingsCpu = std::vformat(T("menu.profiling.timings_cpu_total", "{} ms CPU"), std::make_format_args(cpuMs));
				timingsCard.status = timingsGpu.c_str();
				timingsCard.statusColor = palette.SuccessColor;
				timingsCard.status2 = timingsCpu.c_str();
				timingsCard.status2Color = palette.InfoColor;
			}
		}

		auto& videoMemoryCard = cards[static_cast<size_t>(Panel::VideoMemory)];
		videoMemoryCard.icon = MenuIcons::kGpu;
		videoMemoryCard.title = T(TKEY("tab_video_memory"), "VRAM");
		videoMemoryCard.description = T(TKEY("video_memory_blurb"), "Video memory allocated by the game, each {brand} feature and other mods.");
		const std::string videoMemoryTotal = PerformanceOverlay::GetVideoMemoryTotal();
		if (!overlay.loaded) {
			DescribeUnloadedOverlay(videoMemoryCard);
		} else if (videoMemoryTotal.empty()) {
			videoMemoryCard.status = T(TKEY("video_memory_untracked"), "Not tracked");
			videoMemoryCard.statusColor = palette.Disable;
		} else {
			videoMemoryCard.status = videoMemoryTotal.c_str();
			videoMemoryCard.statusColor = palette.InfoColor;
		}

		const int fittingCards = static_cast<int>(ImGui::GetContentRegionAvail().x / (ImGui::GetFontSize() * kPanelCardMinimumFontWidth));
		const int columns = fittingCards >= static_cast<int>(kPanelCount) ? static_cast<int>(kPanelCount) : std::clamp(fittingCards, kMinimumCardColumns, kTwoRowCardColumns);
		if (!ImGui::BeginTable("##PerformancePanelCards", columns, ImGuiTableFlags_SizingStretchSame))
			return;
		const float cellWidth = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().CellPadding.x * 2.0f * columns) / columns;
		float height = 0.0f;
		for (const auto& card : cards)
			height = std::max(height, Util::OptionCardHeight(card, cellWidth));
		for (size_t i = 0; i < cards.size(); ++i) {
			ImGui::TableNextColumn();
			ImGui::PushID(static_cast<int>(i));
			const auto panel = static_cast<Panel>(i);
			const auto click = Util::OptionCard("##PanelCard", cards[i], selectedPanel == panel, ImVec2(0.0f, height));
			if (click != Util::OptionCardClick::None)
				selectedPanel = panel;
			if (click == Util::OptionCardClick::Action && panel == Panel::Overlay)
				overlay.SetShowInOverlay(!overlay.IsOverlayVisible());
			if (panel == Panel::Benchmark)
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("tab_benchmark_queue_tooltip"), "A number is how many changes are queued for the next run. The queue is not saved; running it or Clear all empties it."));
			if (panel == Panel::VideoMemory && !videoMemoryTotal.empty())
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T(TKEY("video_memory_tooltip"), "Differs from VRAM usage: allocated memory may be unused, and the driver,\nshaders and DirectX 12 are not counted."));
			ImGui::PopID();
		}
		ImGui::EndTable();
	}
}

void PerformanceRenderer::Render(Feature* host)
{
	ApplyPanelRequests();
	DrawPanelCards();
	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	switch (selectedPanel) {
	case Panel::Benchmark:
		if (ImGui::BeginChild("##PerformanceBenchmarkContent", ImVec2(0, 0), false))
			ABTestingManager::GetSingleton()->DrawBenchmarkTab();
		ImGui::EndChild();
		break;
	case Panel::Overlay:
		if (ImGui::BeginChild("##PerformanceOverlayContent", ImVec2(0, 0), false))
			globals::features::performanceOverlay.DrawSettings();
		ImGui::EndChild();
		break;
	case Panel::PassTimings:
		if (ImGui::BeginChild("##PerformanceProfilingContent", ImVec2(0, 0), false))
			ProfilingRenderer::RenderStatistics();
		ImGui::EndChild();
		break;
	case Panel::VideoMemory:
		if (ImGui::BeginChild("##PerformanceVideoMemoryContent", ImVec2(0, 0), false))
			globals::features::performanceOverlay.DrawVideoMemoryPage();
		ImGui::EndChild();
		break;
	case Panel::Presets:
	default:
		if (ImGui::BeginChild("##PerformancePresetsContent", ImVec2(0, 0), false))
			RenderPresets(host);
		ImGui::EndChild();
		break;
	}
}

#undef I18N_KEY_PREFIX
