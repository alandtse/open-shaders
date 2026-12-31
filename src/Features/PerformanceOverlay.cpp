/**
 * @file PerformanceOverlay.cpp
 * @brief Real-time performance monitoring system for Skyrim Open Shaders
 *
 * This module provides comprehensive performance monitoring capabilities including:
 * - Real-time FPS and frame time tracking with configurable update intervals
 * - Interactive draw call analysis with per-shader type performance breakdown
 * - VRAM usage monitoring with visual progress bars
 * - Frame time graphs for pre and post-frame generation analysis
 * - A/B testing support for performance comparison between configurations
 * - Color-coded performance metrics with customizable thresholds
 * - Movable overlay window with persistent positioning
 *
 * The overlay integrates with the A/B testing system to provide live performance
 * comparisons between different shader configurations, helping users optimize
 * their setup for maximum performance while maintaining visual quality.
 *
 */

#include "PerformanceOverlay.h"
#include "CSEditor/Browser/BrowserWidgets.h"
#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Feature.h"
#include "Features/PerformanceOverlay/ABTesting/ABTestAggregator.h"
#include "Features/PerformanceOverlay/ABTesting/ABTesting.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/ProfilingRenderer.h"
#include "State.h"
#include "Utils/DevBenchUx.h"
#include "Utils/FeatureNames.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Game.h"
#include "Utils/UI.h"
#include "Utils/UILayout.h"
#include "Utils/VideoMemoryTracker.h"

#define I18N_KEY_PREFIX "feature.perf_overlay."

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <magic_enum/magic_enum.hpp>
#include <map>
#include <numeric>

// --- Constants ---
constexpr float kDefaultFPS = 60.0f;
constexpr float kDefaultFrameTimeMs = 1000.0f / kDefaultFPS;

// --- Helper Structures and Functions ---

// Helper function to create metric columns with consistent formatting
auto MakeMetricColumn(const auto& theme, auto valueGetter, auto colorGetter, auto formatter, const Util::ColoredTextLines& legend, const Util::ColoredTextLines* cellLegend = nullptr)
{
	return [theme, valueGetter, colorGetter, formatter, legend, cellLegend](const DrawCallRow& row, int) {
		using ValueType = decltype(valueGetter(row));
		if constexpr (std::is_same_v<ValueType, std::optional<float>>) {
			if (!valueGetter(row).has_value()) {
				ImGui::TextDisabled("-");
				return;
			}
			float value = *valueGetter(row);
			ImVec4 color = colorGetter(theme, value, row);
			std::string valueStr = formatter(value, row);
			ImGui::PushStyleColor(ImGuiCol_Text, color);
			ImGui::Text("%s", valueStr.c_str());
			ImGui::PopStyleColor();
		} else {
			float value = valueGetter(row);
			ImVec4 color = colorGetter(theme, value, row);
			std::string valueStr = formatter(value, row);
			ImGui::PushStyleColor(ImGuiCol_Text, color);
			ImGui::Text("%s", valueStr.c_str());
			ImGui::PopStyleColor();
		}
		if (ImGui::IsItemHovered()) {
			if (auto _tt = Util::HoverTooltipWrapper()) {
				const Util::ColoredTextLines& useLegend = cellLegend ? *cellLegend : legend;
				Util::DrawColoredMultiLineTooltip(useLegend);
			}
		}
	};
}

// --- Helper Functions ---
/** @brief Smoothed CPU wait in Present, capped at the unattributed frame time it is carved from. */
static float CalculatePresentTime(float unattributedTime)
{
	return std::min(globals::state->smoothPresentTimeMs, std::max(0.0f, unattributedTime));
}

/** @brief GPU time of the profiled passes, without those the shader type rows already count. */
static float GetCSPassesTime()
{
	const float totalTime = globals::profiler->GetTotalTimeMs();
	for (const auto& result : globals::profiler->GetResults()) {
		if (result.activeGpu && result.name == "Effects")
			return std::max(0.0f, totalTime - result.gpuTimeMs);
	}
	return totalTime;
}

/**
  * @brief Calculates summary data (Other frame time, percentages, cost per call) from measured sum
  * @param smoothedFrameTime The total smoothed frame time
  * @param measuredSum The sum of measured frame times
  * @return Tuple of (otherFrameTime excluding the profiled passes and Present and clamped at zero, otherPercent, totalCostPerCall)
  */
static std::tuple<float, float, float> CalculateSummaryData(float smoothedFrameTime, float measuredSum)
{
	float totalSmoothedDrawCalls = globals::state->GetTotalSmoothedDrawCalls();
	float unattributedTime = std::max(0.0f, Util::CalculateOtherFrameTime(smoothedFrameTime, measuredSum) - GetCSPassesTime());
	float otherFrameTime = std::max(0.0f, unattributedTime - CalculatePresentTime(unattributedTime));
	float otherPercent = Util::CalculatePercentage(otherFrameTime, smoothedFrameTime);
	float totalCostPerCall = Util::CalculateCostPerCall(smoothedFrameTime, totalSmoothedDrawCalls);
	return { otherFrameTime, otherPercent, totalCostPerCall };
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	PerformanceOverlay::Settings,
	ShowWeatherPicker,
	ShowDrawCalls,
	ShowVRAM,
	ShowCSPasses,
	ShowRenderTargets,
	ShowVideoMemory,
	TrackVideoMemory,
	ShowFPS,
	ShowPreFGFrameTimeGraph,
	ShowPostFGFrameTimeGraph,
	UpdateInterval,
	FrameHistorySize,
	TextSize,
	BackgroundOpacity,
	ShowBorder,
	Position,
	PositionSet,
	Style,
	TargetFPS,
	ColorCodeValues,
	HighlightStutters,
	HiddenProfilerGroups)

static const char* GetShaderTypeTooltip(RE::BSShader::Type type)
{
	switch (type) {
	case RE::BSShader::Type::Grass:
		return T(TKEY("tip_grass"), "Draw calls using the Grass shader. Typically many, but each is usually cheap.");
	case RE::BSShader::Type::Sky:
		return T(TKEY("tip_sky"), "Draw calls for the sky dome, clouds, and related effects.");
	case RE::BSShader::Type::Water:
		return T(TKEY("tip_water"), "Draw calls for water surfaces and effects.");
	case RE::BSShader::Type::Lighting:
		return T(TKEY("tip_lighting"), "Draw calls for dynamic and static lighting passes.");
	case RE::BSShader::Type::Effect:
		return T(TKEY("tip_effect"), "Draw calls for special effects, particles, and post-processing.");
	case RE::BSShader::Type::Utility:
		return T(TKEY("tip_utility"), "Draw calls for utility passes, such as shadow masks or G-buffer fills.");
	case RE::BSShader::Type::DistantTree:
		return T(TKEY("tip_distant_tree"), "Draw calls for distant tree rendering (LOD vegetation).");
	case RE::BSShader::Type::Particle:
		return T(TKEY("tip_particle"), "Draw calls for particle systems (smoke, sparks, etc.).");
	case RE::BSShader::Type::BloodSplatter:
		return T(TKEY("tip_blood_splatter"), "Draw calls for blood splatter effects.");
	case RE::BSShader::Type::ImageSpace:
		return T(TKEY("tip_image_space"), "Draw calls for image space post-processing effects.");
	default:
		return T(TKEY("tip_generic_shader"), "Draw calls for this shader type.");
	}
}

// ============================================================================
// VIRTUAL OVERRIDES (Feature.h interface)
// ============================================================================

void PerformanceOverlay::DrawSettings()
{
	if (!IsOverlayVisible()) {
		Util::TextUnformattedDisabled(T(TKEY("overlay_off_hint"), "Turn the overlay on with the power button on its card to change its settings."));
		return;
	}

	{
		Util::SectionCard card("##OverlayStyle", ICON_TI_CHART_BAR, T(TKEY("style"), "Style"));
		const std::array<const char*, static_cast<size_t>(PerfOverlayStyle::Count)> styleLabels = {
			T(TKEY("style_classic"), "Classic"),
			T(TKEY("style_osd"), "OSD"),
			T(TKEY("style_compact_bar"), "Compact Bar"),
			T(TKEY("style_analysis"), "Analysis"),
			T(TKEY("style_minimal"), "Minimal"),
		};
		const std::array<const char*, static_cast<size_t>(PerfOverlayStyle::Count)> styleHints = {
			T(TKEY("style_classic_hint"), "The original layout, with the draw call table and render pass graph."),
			T(TKEY("style_osd_hint"), "An on-screen display in the style of hardware monitors: coloured labels, aligned values and a spike-style frametime graph."),
			T(TKEY("style_compact_bar_hint"), "One slim line of key numbers with a small sparkline. Takes the least room."),
			T(TKEY("style_analysis_hint"), "Now / Avg / Min / Max for each metric over the last 5 seconds, with a framed graph and a target frametime line."),
			T(TKEY("style_minimal_hint"), "A single large FPS number with frametime and 1% low beneath it."),
		};
		int style = static_cast<int>(GetStyle());
		if (Util::SegmentedControl("##OverlayStyleSelect", styleLabels.data(), static_cast<int>(styleLabels.size()), style))
			this->settings.Style = style;
		Util::SettingHint(styleHints[static_cast<size_t>(style)], false);

		if (GetStyle() != PerfOverlayStyle::Classic) {
			Util::SettingColumns columns("##OverlayStyleColumns", 3, 9.0f);
			Util::FitNextItemWithLabel(T(TKEY("target_fps"), "Target FPS"));
			ImGui::SliderFloat(T(TKEY("target_fps"), "Target FPS"), &this->settings.TargetFPS, Settings::kMinTargetFPS, Settings::kMaxTargetFPS, "%.0f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("target_fps_tooltip"), "The frame rate you aim for. Readouts turn amber below 95% of it and red below 75%, and the graph draws a line at its frametime."));
			columns.Next();
			ImGui::Checkbox(T(TKEY("color_code_values"), "Colour-Code Values"), &this->settings.ColorCodeValues);
			columns.Next();
			ImGui::Checkbox(T(TKEY("highlight_stutters"), "Highlight Stutters"), &this->settings.HighlightStutters);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("highlight_stutters_tooltip"), "Draws graph spikes red when a frame takes more than twice the smoothed frametime."));
		}
	}

	{
		Util::SectionCard card("##OverlayDisplay", ICON_TI_EYE, T(TKEY("display_options"), "Display Options"));
		Util::SettingColumns columns("##OverlayDisplayColumns", 3, 9.0f);
		ImGui::Checkbox(T(TKEY("show_fps"), "Show FPS Counter"), &this->settings.ShowFPS);
		ImGui::Checkbox(T(TKEY("show_draw_calls"), "Show Draw Calls"), &this->settings.ShowDrawCalls);
		columns.Next();
		ImGui::Checkbox(T(TKEY("show_vram"), "Show VRAM Usage"), &this->settings.ShowVRAM);
		DrawTrackVideoMemoryToggle();
		const bool tracking = Util::VideoMemoryTracker::GetLedger() != nullptr;
		ImGui::BeginDisabled(!tracking);
		ImGui::Checkbox(T(TKEY("show_video_memory"), "Show VRAM Breakdown"), &this->settings.ShowVideoMemory);
		ImGui::EndDisabled();
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(tracking ? T(TKEY("show_video_memory_tooltip"), "The largest users of video memory, in the Classic style.\nThe VRAM card on the Performance page lists them all.") :
											  T(TKEY("show_video_memory_untracked"), "Turn on Track VRAM and restart the game to use this."));
		}
		ImGui::Checkbox(T(TKEY("show_cs_passes"), "Show OS Render Passes"), &this->settings.ShowCSPasses);
		ImGui::Checkbox(T(TKEY("show_render_targets"), "Show Render Targets"), &this->settings.ShowRenderTargets);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("show_render_targets_tooltip"), "Draw calls and GPU time per render target the game draws into, including\nshadow maps. GPU time runs from the first draw into a target to the next draw\ninto another, idle time included, so passes issued in between count toward the\nearlier target; the frame's last target ends at Present."));
		}
		columns.Next();
		bool isFrameGenerationActive = globals::features::upscaling.IsFrameGenerationActive();
		if (this->settings.ShowFPS && isFrameGenerationActive) {
			ImGui::Checkbox(T(TKEY("show_pre_fg_graph"), "Show Pre-FG Frametime Graph"), &this->settings.ShowPreFGFrameTimeGraph);

			ImGui::Checkbox(T(TKEY("show_post_fg_graph"), "Show Post-FG Frametime Graph"), &this->settings.ShowPostFGFrameTimeGraph);
			if (ImGui::IsItemHovered()) {
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("post_fg_graph_tooltip"), "AMD FSR Frame Generation timing is calculated assuming 2x Pre-FG.\nNVIDIA DLSS Frame Generation timing is derived from the driver's reported flip count per real frame."));
				}
			}
		} else if (this->settings.ShowFPS) {
			ImGui::Checkbox(T(TKEY("show_frametime_graph"), "Show Frametime Graph"), &this->settings.ShowPreFGFrameTimeGraph);
		}
	}

	// Collapsed by default: a chip per feature takes several rows
	if (this->settings.ShowCSPasses && ImGui::CollapsingHeader(T(TKEY("pass_filter"), "Pass Filter")))
		DrawProfilerGroupFilter();

	{
		Util::SectionCard card("##OverlayAppearance", ICON_TI_PALETTE, T(TKEY("appearance"), "Appearance"));
		{
			Util::SettingColumns columns("##OverlayAppearanceColumns", 2, 14.0f);
			Util::FitNextItemWithLabel(T(TKEY("text_size"), "Text Size"));
			ImGui::SliderFloat(T(TKEY("text_size"), "Text Size"), &this->settings.TextSize, 0.8f, 1.2f, "%.2f");
			Util::FitNextItemWithLabel(T(TKEY("bg_opacity"), "Background Opacity"));
			ImGui::SliderFloat(T(TKEY("bg_opacity"), "Background Opacity"), &this->settings.BackgroundOpacity, 0.0f, 1.0f, "%.2f");
			columns.Next();
			Util::FitNextItemWithLabel(T(TKEY("update_interval"), "FPS Smoothing"));
			ImGui::SliderFloat(T(TKEY("update_interval"), "FPS Smoothing"), &this->settings.UpdateInterval, 0.001f, PerformanceOverlay::Settings::kMaxUpdateInterval, "%.2f s");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("update_interval_tooltip"), "How long the FPS readout averages over. It updates every frame; higher values steady it, lower values follow changes faster. Avg and 1% low refresh at this rate too (at most 4 times a second)."));
			Util::FitNextItemWithLabel(T(TKEY("frame_history_size"), "Frame History Size"));
			ImGui::SliderInt(T(TKEY("frame_history_size"), "Frame History Size"), &this->settings.FrameHistorySize,
				this->settings.kMinFrameHistorySize, this->settings.kMaxFrameHistorySize, "%d", ImGuiSliderFlags_AlwaysClamp);
		}

		// Position is part of the appearance: the buttons share a line with the border toggle
		ImGui::Checkbox(T(TKEY("show_border"), "Show Border"), &this->settings.ShowBorder);
		ImGui::SameLine();
		if (Util::Button(T(TKEY("reset_position"), "Reset Position"))) {
			this->settings.PositionSet = false;
		}
		ImGui::SameLine();
		if (Util::Button(T(TKEY("restore_defaults"), "Restore Defaults"))) {
			RestoreDefaultSettings();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("restore_defaults_tooltip"), "Restores Performance Overlay settings to defaults, including graphs, appearance, and update intervals."));
		}
	}
}

void PerformanceOverlay::DrawTrackVideoMemoryToggle()
{
	ImGui::Checkbox(T(TKEY("track_video_memory"), "Track VRAM"), &this->settings.TrackVideoMemory);
	Util::UI::RestartGatedAnnotate(bootSnapshot, settings, &Settings::TrackVideoMemory,
		T(TKEY("track_video_memory_tooltip"), "Records what allocates video memory, for the VRAM card and overlay and each\nfeature's cost label. No cost per frame."));
}

bool PerformanceOverlay::IsProfilerGroupShown(std::string_view group) const
{
	return std::ranges::find(this->settings.HiddenProfilerGroups, group) == this->settings.HiddenProfilerGroups.end();
}

void PerformanceOverlay::SetProfilerGroupShown(std::string_view group, bool shown)
{
	auto& hidden = this->settings.HiddenProfilerGroups;
	if (shown == IsProfilerGroupShown(group))
		return;
	if (shown)
		std::erase(hidden, group);
	else
		hidden.emplace_back(group);

	// Also reached from other features' pages, where nothing tracks this feature's edits.
	globals::sceneSettingsManager->CaptureExternalFeatureChanges(this, true);
	globals::state->CheckFeatureSettingsChanged(this);
	globals::state->InvalidateEditsUnderBaselines(this);
}

bool PerformanceOverlay::IsOverlayVisible() const
{
	return globals::menu->GetSettings().ShowPerformanceOverlay;
}

void PerformanceOverlay::SetShowInOverlay(bool shown)
{
	globals::menu->overlayVisible = shown;
	auto& menuSettings = globals::menu->GetSettings();
	if (menuSettings.ShowPerformanceOverlay == shown)
		return;
	menuSettings.ShowPerformanceOverlay = shown;
	// The hotkey works with the menu closed, so don't wait for it to close.
	globals::state->SaveCoreSettings(::State::SELF_SAVING_SETTINGS);
}

void PerformanceOverlay::DrawProfilerGroupFilter()
{
	// Groups reporting now, then hidden ones that are not, so those can still be shown again.
	auto groups = ProfilingRenderer::GetActiveGroups();
	for (const auto& group : this->settings.HiddenProfilerGroups) {
		if (std::ranges::find(groups, group) == groups.end())
			groups.push_back(group);
	}

	Util::SettingHint(T(TKEY("pass_filter_hint"), "Pick which features' passes the graph shows. Right-click a group on the Profiling page, or use a feature's cost chip, to do the same."), false);
	if (groups.empty()) {
		ImGui::TextDisabled("%s", T("menu.profiling.no_timing_data_world", "No timing data available (enter game world)"));
		return;
	}

	// Listed by the name shown, as (label, group) pairs
	std::vector<std::pair<std::string, std::string>> chips;
	chips.reserve(groups.size());
	for (const auto& group : groups)
		chips.emplace_back(ProfilingRenderer::GetGroupDisplayName(group), group);
	std::ranges::sort(chips);

	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	bool first = true;
	for (const auto& [label, group] : chips) {
		if (!first)
			BrowserUI::SameLineIfFits(BrowserUI::MeasureChip(label.c_str(), false) + spacing);
		first = false;
		ImGui::PushID(group.c_str());
		const bool shown = IsProfilerGroupShown(group);
		if (BrowserUI::FilterChip("##ProfilerGroup", { .label = label.c_str() }, shown))
			SetProfilerGroupShown(group, !shown);
		ImGui::PopID();
	}

	const bool anyHidden = !this->settings.HiddenProfilerGroups.empty();
	{
		Util::DisableGuard disable(!anyHidden);
		if (Util::Button(T(TKEY("show_all_passes"), "Show All")))
			this->settings.HiddenProfilerGroups.clear();
	}
	ImGui::SameLine();
	{
		const bool allHidden = std::ranges::none_of(groups, [this](const std::string& group) { return IsProfilerGroupShown(group); });
		Util::DisableGuard disable(allHidden);
		if (Util::Button(T(TKEY("hide_all_passes"), "Hide All")))
			this->settings.HiddenProfilerGroups = groups;
	}
}

void PerformanceOverlay::SaveSettings(json& j)
{
	// Persist all overlay settings to JSON
	j = this->settings;  // uses NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT
}

void PerformanceOverlay::LoadSettings(json& j)
{
	try {
		// Load all settings from JSON (missing fields use defaults)
		this->settings = j.get<PerformanceOverlay::Settings>();
	} catch (...) {
		// Fallback to defaults if JSON is invalid
		this->settings = PerformanceOverlay::Settings{};
	}
	this->settings.FrameHistorySize = std::clamp(this->settings.FrameHistorySize, Settings::kMinFrameHistorySize, Settings::kMaxFrameHistorySize);
	this->settings.Style = std::clamp(this->settings.Style, 0, static_cast<int>(PerfOverlayStyle::Count) - 1);
	this->settings.TargetFPS = std::isfinite(this->settings.TargetFPS) ? std::clamp(this->settings.TargetFPS, Settings::kMinTargetFPS, Settings::kMaxTargetFPS) : Settings{}.TargetFPS;
	this->settings.UpdateInterval = std::isfinite(this->settings.UpdateInterval) ? std::clamp(this->settings.UpdateInterval, 0.001f, Settings::kMaxUpdateInterval) : Settings{}.UpdateInterval;
	// Hand-edited configs: drop empty and repeated groups
	auto& hidden = this->settings.HiddenProfilerGroups;
	std::erase_if(hidden, [](const std::string& group) { return group.empty(); });
	for (auto& group : hidden)
		group = Util::OwningFeature(group);
	std::ranges::sort(hidden);
	hidden.erase(std::unique(hidden.begin(), hidden.end()), hidden.end());
	// Ensure history buffers match loaded size
	this->state.frameTimeHistory.Resize(this->settings.FrameHistorySize);
	this->state.postFGFrameTimeHistory.Resize(this->settings.FrameHistorySize);
}

void PerformanceOverlay::RestoreDefaultSettings()
{
	this->settings = PerformanceOverlay::Settings{};
	// Reset runtime buffers/state to match defaults
	this->state.frameTimeHistory.Resize(this->settings.FrameHistorySize);
	this->state.postFGFrameTimeHistory.Resize(this->settings.FrameHistorySize);
	this->state.smoothFps = 0.0f;
	this->state.smoothFrameTimeMs = 0.0f;
	this->state.postFGSmoothFps = 0.0f;
	this->state.postFGSmoothFrameTimeMs = 0.0f;
	ResetFrameStats();
	this->state.minFrameTime = 1000.0f;
	this->state.maxFrameTime = 0.0f;
	this->state.smoothedMinFrameTime = 0.0f;
	this->state.smoothedMaxFrameTime = 50.0f;
}

void PerformanceOverlay::ResetWindowLayout()
{
	this->settings.PositionSet = false;
}

void PerformanceOverlay::DataLoaded()
{
	ABTestingManager::RegisterSettingActions();
	this->state.frameTimeHistory.Resize(this->settings.FrameHistorySize);
	this->state.postFGFrameTimeHistory.Resize(this->settings.FrameHistorySize);
}

void PerformanceOverlay::PreCreateRenderTargets()
{
	bootSnapshot.LatchIfNeeded(settings);
	if (!bootSnapshot.Boot(&Settings::TrackVideoMemory))
		return;
	Util::VideoMemoryTracker::Install(Util::AsReal(globals::game::renderer->GetRuntimeData().forwarder));
	if (auto* ledger = Util::VideoMemoryTracker::GetLedger())
		ledger->BeginTargetSetup();
}

void PerformanceOverlay::DrawOverlay()
{
	auto* menu = Menu::GetSingleton();

	if (!globals::state || !menu) {
		return;
	}
	if (!ImGui::GetCurrentContext()) {
		return;
	}
	if (!IsOverlayVisible()) {
		return;
	}

	if (GetStyle() != PerfOverlayStyle::Classic) {
		DrawStyledOverlay();
		return;
	}

	// Build draw call rows ONCE per frame and reuse
	auto [mainRows, summaryRows] = this->BuildDrawCallRows();
	std::vector<DrawCallRow> allRows = mainRows;
	allRows.insert(allRows.end(), summaryRows.begin(), summaryRows.end());

	// Set window flags - no decoration and only movable when ShowBorder is true
	ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoDecoration;

	// Only allow mouse interaction when the main menu is open
	if (!menu->IsOpen()) {
		windowFlags |= ImGuiWindowFlags_NoInputs;
	}

	if (!this->settings.ShowBorder) {
		windowFlags |= ImGuiWindowFlags_NoBackground;
	} else {
		windowFlags &= ~ImGuiWindowFlags_NoDecoration;
		windowFlags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse;
	}

	// Set background opacity
	ImGui::PushStyleColor(ImGuiCol_WindowBg,
		ImVec4(ImGui::GetStyleColorVec4(ImGuiCol_WindowBg).x,
			ImGui::GetStyleColorVec4(ImGuiCol_WindowBg).y,
			ImGui::GetStyleColorVec4(ImGuiCol_WindowBg).z,
			this->settings.BackgroundOpacity));

	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, this->settings.ShowBorder ? ImGui::GetStyle().WindowBorderSize : 0.0f);

	const float scale = Util::GetUIScale();

	// Default placement is not a user edit: only a drag saves a position.
	if (this->settings.PositionSet) {
		defaultPlacement.reset();
		ImGui::SetNextWindowPos(this->settings.Position, ImGuiCond_FirstUseEver);
	} else if (!defaultPlacement) {
		// Whole pixels, as ImGui truncates window positions.
		const float defaultPad = std::floor(Settings::kDefaultWindowPadding * scale);
		defaultPlacement = ImVec2(defaultPad, defaultPad);
		ImGui::SetNextWindowPos(*defaultPlacement);
	}

	// Sized to its content every frame, so it shrinks when sections are hidden and ignores a stale saved size
	windowFlags |= ImGuiWindowFlags_AlwaysAutoResize;
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Settings::kClassicWindowPadding.x * scale, Settings::kClassicWindowPadding.y * scale));

	// Create the window
	Util::BeginWithRoundedClose(std::format("{}{}", T(TKEY("overlay_title"), "Performance Overlay"), kWindowId).c_str(), nullptr, windowFlags);

	const ImVec2 placedPos = this->settings.PositionSet ? this->settings.Position : *defaultPlacement;
	if (ImGui::IsWindowAppearing()) {
		ImGui::SetWindowPos(placedPos);
	}

	ImVec2 currentPos = ImGui::GetWindowPos();
	if (currentPos.x != placedPos.x || currentPos.y != placedPos.y) {
		this->settings.Position = currentPos;
		this->settings.PositionSet = true;
	}

	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * scale, 3.0f * scale));
	ImGui::SetWindowFontScale(this->settings.TextSize);

	this->UpdateGraphValues();
	DrawClassicStyle(mainRows, summaryRows);

	ImGui::PopStyleVar();             // ItemSpacing
	ImGui::SetWindowFontScale(1.0f);  // Reset font scale

	// --- A/B Test Section ---
	DrawABTestSection(allRows);

	ImGui::End();
	ImGui::PopStyleVar(2);   // WindowPadding, WindowBorderSize
	ImGui::PopStyleColor();  // WindowBg
}

void PerformanceOverlay::DrawRenderTargets()
{
	const auto rows = this->renderTargetStats.GetRows();
	if (this->renderTargetStats.IsSpanLimitHit() || this->renderTargetStats.IsBindingLimitHit())
		ImGui::TextUnformatted(T(TKEY("render_targets_limit"), "Some draws were not timed (limit reached)."));
	if (rows.empty())
		return;

	if (ImGui::BeginTable("##RenderTargets", 3, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) {
		ImGui::TableSetupColumn(T(TKEY("render_target"), "Render Target"));
		ImGui::TableSetupColumn(T(TKEY("draw_calls"), "Draw Calls"));
		ImGui::TableSetupColumn(T(TKEY("gpu_time"), "GPU Time"));
		ImGui::TableHeadersRow();
		for (const auto& row : rows) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(row.name.c_str());
			ImGui::TableNextColumn();
			ImGui::Text("%.0f", row.drawCalls);
			ImGui::TableNextColumn();
			ImGui::Text("%.2f ms", row.gpuMs);
		}
		ImGui::EndTable();
	}
}

json PerformanceOverlay::GetDiagnostics()
{
	json rows = json::array();
	for (const auto& row : this->renderTargetStats.GetRows())
		rows.push_back({ { "name", row.name }, { "drawCalls", row.drawCalls }, { "gpuMs", row.gpuMs } });
	return {
		{ "renderTargets", {
							   { "enabled", this->settings.ShowRenderTargets },
							   { "timedGpuMs", this->renderTargetStats.GetTimedMs() },
							   { "resolvedShare", this->renderTargetStats.GetResolvedShare() },
							   { "spanLimitHit", this->renderTargetStats.IsSpanLimitHit() },
							   { "bindingLimitHit", this->renderTargetStats.IsBindingLimitHit() },
							   { "rows", std::move(rows) },
						   } },
	};
}

void PerformanceOverlay::OnDraw()
{
	if (this->settings.ShowRenderTargets)
		this->renderTargetStats.CountDraw();
}

void PerformanceOverlay::Reset()
{
	if (this->settings.ShowRenderTargets)
		this->renderTargetStats.EndFrame();
	else
		this->renderTargetStats.Clear();
}

// ============================================================================
// A/B TESTING FUNCTIONS
// ============================================================================

// --- ABTestAggregator integration ---
ABTestAggregator& PerformanceOverlay::GetABTestAggregator()
{
	auto* abTestingManager = ABTestingManager::GetSingleton();
	return abTestingManager->GetAggregator();
}

namespace
{
	/** @brief Draws the SteamVR compositor comparison for the A/B test; VR only. */
	void DrawABTestCompositorTable(const ABTestingManager& manager)
	{
		const auto& stats = manager.GetCompositorStats();
		const auto a = stats.Summarize(ABVariant::A);
		const auto b = stats.Summarize(ABVariant::B);

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("abtest_compositor"), "SteamVR Compositor"));
		if (!manager.IsCompositorTimingAvailable() || (a.frames == 0 && b.frames == 0)) {
			ImGui::TextDisabled("%s", T(TKEY("abtest_compositor_none"), "No compositor frame timing was reported yet."));
			return;
		}

		if (!ImGui::BeginTable("ABTestCompositorTable", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
			return;
		ImGui::TableSetupColumn(T(TKEY("abtest_compositor_metric"), "Metric"));
		ImGui::TableSetupColumn("A");
		ImGui::TableSetupColumn("B");
		ImGui::TableSetupColumn(T(TKEY("abtest_compositor_delta"), "B - A"));
		ImGui::TableHeadersRow();

		const auto row = [](const char* label, float valueA, float valueB, const char* format) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(label);
			ImGui::TableNextColumn();
			ImGui::Text(format, valueA);
			ImGui::TableNextColumn();
			ImGui::Text(format, valueB);
			ImGui::TableNextColumn();
			ImGui::Text("%+.2f", valueB - valueA);
		};
		row(T(TKEY("abtest_compositor_app_gpu"), "Application GPU (ms)"), a.meanApplicationGpuMs, b.meanApplicationGpuMs, "%.2f");
		row(T(TKEY("abtest_compositor_total_gpu"), "Total render GPU (ms)"), a.meanTotalRenderGpuMs, b.meanTotalRenderGpuMs, "%.2f");
		row(T(TKEY("abtest_compositor_gpu"), "Compositor GPU (ms)"), a.meanCompositorRenderGpuMs, b.meanCompositorRenderGpuMs, "%.2f");
		row(T(TKEY("abtest_compositor_cpu"), "Compositor CPU (ms)"), a.meanCompositorRenderCpuMs, b.meanCompositorRenderCpuMs, "%.2f");
		row(T(TKEY("abtest_compositor_interval"), "Frame interval (ms)"), a.meanClientFrameIntervalMs, b.meanClientFrameIntervalMs, "%.2f");
		row(T(TKEY("abtest_compositor_dropped"), "Dropped frames"), static_cast<float>(a.droppedFrames), static_cast<float>(b.droppedFrames), "%.0f");
		row(T(TKEY("abtest_compositor_reprojected"), "Reprojected frames"), static_cast<float>(a.reprojectedFrames), static_cast<float>(b.reprojectedFrames), "%.0f");
		row(T(TKEY("abtest_compositor_frames"), "Frames sampled"), static_cast<float>(a.frames), static_cast<float>(b.frames), "%.0f");
		ImGui::EndTable();
	}
}

/**
  * @brief Draws the A/B test results table with comprehensive performance comparison
  *
  * This function renders a detailed table showing performance metrics for both Variant A (USER config)
  * and Variant B (TEST config), including:
  * - Average and median frame times for each shader type
  * - Performance deltas and percentage differences
  * - Color-coded indicators for better/worse performance
  * - Statistical validity assessment with tooltips
  * - Sortable columns for easy analysis
  *
  * The table provides both main rows (individual shader types) and summary rows (Total, Other)
  * to give users a complete picture of performance differences between configurations.
  *
  * @note This function requires an active A/B test with aggregated results
  */
void PerformanceOverlay::DrawABTestResultsTable()
{
	auto* abTestingManager = ABTestingManager::GetSingleton();
	auto& aggregator = abTestingManager->GetAggregator();
	auto results = aggregator.GetAggregatedResults();
	if (results.empty())
		return;

	auto* menu = Menu::GetSingleton();
	const auto& theme = menu->GetTheme();

	DrawABTestStatisticalValidity(theme, aggregator);

	std::vector<DrawCallRow> mainRows, summaryRows;
	ConvertABTestResultsToRows(results, mainRows, summaryRows);

	ABTestLegends legends = BuildABTestLegends(theme);

	auto columns = BuildABTestResultsTableColumns(theme, legends);

	std::vector<std::function<bool(const DrawCallRow&, const DrawCallRow&, bool)>> sorters;
	for (const auto& col : columns) sorters.push_back(col.sortFunc);
	std::vector<DrawCallRow> mainRowsCopy = mainRows;
	std::vector<DrawCallRow> summaryRowsCopy = summaryRows;
	Util::ShowSortedStringTableCustom<DrawCallRow>(
		"ABTestResultsTable",
		[&columns]() { std::vector<std::string> h; for (const auto& c : columns) h.push_back(c.header); return h; }(),
		mainRowsCopy,
		0,     // Default sort column (Shader Type)
		true,  // Default ascending
		sorters,
		[&columns](int rowIdx, int colIdx, const DrawCallRow& row) {
			(void)rowIdx;
			columns[colIdx].cellRender(row, colIdx);
		},
		summaryRowsCopy,
		ImVec2(0.0f, 0.0f),
		true,
		ImGuiTableFlags_BordersInner | ImGuiTableFlags_BordersOuterV);

	if (globals::game::isVR)
		DrawABTestCompositorTable(*abTestingManager);
}

/**
  * @brief Draws statistical validity information for A/B test results
  *
  * This function displays test duration, valid frame counts, and exclusion rates
  * with color-coded indicators for statistical validity. It helps users understand
  * whether the A/B test results are reliable and statistically significant.
  *
  * @param theme The current UI theme settings
  * @param aggregator The A/B test aggregator containing test statistics
  */
void PerformanceOverlay::DrawABTestStatisticalValidity(const Menu::ThemeSettings& theme, const ABTestAggregator& aggregator) const
{
	float totalDuration = aggregator.GetTotalTestDuration();
	int totalFrames = aggregator.GetTotalFrameCount();
	int excludedFrames = 0;
	bool hasSamplesA = false;
	bool hasSamplesB = false;
	for (const auto& interval : aggregator.GetIntervals()) {
		excludedFrames += interval.excludedFrames;
		hasSamplesA = hasSamplesA || (interval.variant == ABVariant::A && !interval.frameRows.empty());
		hasSamplesB = hasSamplesB || (interval.variant == ABVariant::B && !interval.frameRows.empty());
	}
	int validFrames = totalFrames;
	int totalWithExcluded = totalFrames + excludedFrames;
	float validPercent = (totalWithExcluded > 0) ? (100.0f * validFrames / totalWithExcluded) : 100.0f;

	bool hasBothVariants = hasSamplesA && hasSamplesB;
	bool hasEnoughSamples = validFrames >= kMinimumSamplesForValidity;
	bool hasGoodDuration = totalDuration >= kMinimumTestDuration;
	bool hasLowExclusionRate = validPercent >= kMinimumValidFramesPercent;
	bool isStatisticallyValid = hasBothVariants && hasEnoughSamples && hasGoodDuration && hasLowExclusionRate;

	ImVec4 validityColor = theme.Palette.Text;
	if (isStatisticallyValid) {
		validityColor = theme.StatusPalette.SuccessColor;
	} else if (hasBothVariants && validFrames >= kMinimumSamplesForMarginal && totalDuration >= kMinimumDurationForMarginal) {
		validityColor = theme.StatusPalette.Warning;
	} else {
		validityColor = theme.StatusPalette.Error;
	}

	ImGui::PushStyleColor(ImGuiCol_Text, validityColor);
	ImGui::Text(T(TKEY("test_duration_line"), "Test Duration: %.1f seconds | Valid Frames: %d/%d (%.1f%%) | Excluded: %d"),
		totalDuration, validFrames, totalWithExcluded, validPercent, excludedFrames);
	ImGui::PopStyleColor();
	if (ImGui::IsItemHovered()) {
		if (auto _tt = Util::HoverTooltipWrapper()) {
			char validStr[128], marginalStr[128];
			snprintf(validStr, sizeof(validStr), T(TKEY("validity_valid_fmt"), "Statistically valid (>%d samples, >%.0fs duration, >%.0f%% valid)"), kMinimumSamplesForValidity, static_cast<float>(kMinimumTestDuration), kMinimumValidFramesPercent);
			snprintf(marginalStr, sizeof(marginalStr), T(TKEY("validity_marginal_fmt"), "Marginal validity (>%d samples, >%.0fs duration)"), kMinimumSamplesForMarginal, static_cast<float>(kMinimumDurationForMarginal));
			Util::ColoredTextLines validityLegend = {
				{ T(TKEY("validity_legend_body"), "Valid frames are those not excluded as outliers.\nA low percentage may indicate instability or test interruptions.\nExcluded frames are those with frame times > 3x median or > 100ms.\nThis removes shader compilation spikes, JSON loading overhead, and other anomalies\nthat would skew the performance comparison."), theme.Palette.Text },
				{ "", theme.Palette.Text },
				{ validStr, theme.StatusPalette.SuccessColor },
				{ marginalStr, theme.StatusPalette.Warning },
				{ T(TKEY("validity_insufficient"), "Insufficient data for reliable results"), theme.StatusPalette.Error }
			};
			Util::DrawColoredMultiLineTooltip(validityLegend);
		}
	}
}

/**
  * @brief Converts A/B test aggregated results into table rows
  *
  * This function transforms aggregated A/B test statistics into DrawCallRow structures
  * suitable for display in the performance overlay table. It separates main shader type
  * rows from summary rows (Total, Other) and assigns appropriate tooltips.
  *
  * @param results The aggregated A/B test results
  * @param mainRows Output vector for individual shader type rows
  * @param summaryRows Output vector for summary rows (Total, Other)
  */
void PerformanceOverlay::ConvertABTestResultsToRows(const std::vector<AggregatedDrawCallStats>& results, std::vector<DrawCallRow>& mainRows, std::vector<DrawCallRow>& summaryRows) const
{
	mainRows.clear();
	summaryRows.clear();
	for (const auto& stat : results) {
		DrawCallRow row;
		row.label = stat.label;
		row.shaderType = stat.shaderType;
		row.frameTime = stat.meanA;
		row.percent = (stat.meanA > 0.0f) ? (stat.meanA / (stat.meanA + stat.meanB) * 100.0f) : 0.0f;
		row.costPerCall = stat.medianA;
		row.enabled = true;
		row.testFrameTime = stat.meanB;
		row.testCostPerCall = stat.medianB;
		if (row.shaderType >= 0) {
			row.tooltip = GetShaderTypeTooltip(static_cast<RE::BSShader::Type>(row.shaderType));
		} else {
			auto maybeSpecialType = magic_enum::enum_cast<SpecialShaderType>(row.shaderType);
			if (maybeSpecialType.has_value()) {
				switch (*maybeSpecialType) {
				case SpecialShaderType::Total:
					row.tooltip = T(TKEY("tip_total"), "Total frame time.");
					break;
				case SpecialShaderType::Other:
					row.tooltip = T(TKEY("tip_other_abtest"), "Frame time not attributed to any measured shader type. This includes UI, post-processing, engine work, and any GPU activity not directly measured by the overlay.");
					break;
				case SpecialShaderType::CSPasses:
					row.tooltip = T(TKEY("tip_cs_passes"), "GPU time spent in {brand} compute passes (profiled).");
					break;
				}
			}
		}
		if (row.shaderType < 0) {
			summaryRows.push_back(row);
		} else {
			mainRows.push_back(row);
		}
	}
}

/**
  * @brief Builds color-coded legends for A/B test table columns
  *
  * This function creates comprehensive tooltip legends for each A/B test column,
  * explaining the meaning of colors and values. The legends help users understand
  * performance comparisons between Variant A (USER) and Variant B (TEST) configurations.
  *
  * @param theme The current UI theme settings
  * @return ABTestLegends structure containing all column legends
  */
ABTestLegends PerformanceOverlay::BuildABTestLegends(const Menu::ThemeSettings& theme) const
{
	ABTestLegends legends;

	legends.shaderType = {
		T(TKEY("col_shader_type"), "Shader Type"),
		{ { T(TKEY("ableg_shader_type_desc"), "Shader Type: The type of shader being measured."), theme.Palette.Text },
			{ T(TKEY("ableg_shader_type_toggle"), "Click to toggle shader on/off for performance testing."), theme.Palette.Text } }
	};

	legends.aAvg = {
		T(TKEY("col_a_avg"), "A Avg (ms)"),
		{ { T(TKEY("ableg_a_avg_desc"), "A Avg (ms): Average frame time for Variant A (USER config)."), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("ableg_color_vs_b"), "Color Legend (compared to Variant B):"), theme.Palette.Text },
			{ T(TKEY("ableg_better_than_b"), "  Better (lower than B)"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("ableg_worse_than_b"), "  Worse (higher than B)"), theme.StatusPalette.Error },
			{ T(TKEY("ableg_same_as_b"), "  Same as B"), theme.Palette.Text } }
	};

	legends.bAvg = {
		T(TKEY("col_b_avg"), "B Avg (ms)"),
		{ { T(TKEY("ableg_b_avg_desc"), "B Avg (ms): Average frame time for Variant B (TEST config)."), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("ableg_color_vs_a"), "Color Legend (compared to Variant A):"), theme.Palette.Text },
			{ T(TKEY("ableg_better_than_a"), "  Better (lower than A)"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("ableg_worse_than_a"), "  Worse (higher than A)"), theme.StatusPalette.Error },
			{ T(TKEY("ableg_same_as_a"), "  Same as A"), theme.Palette.Text } }
	};

	legends.delta = {
		T(TKEY("col_delta"), "Delta (ms)"),
		{ { T(TKEY("ableg_delta_desc"), "Delta (ms): Difference between Variant B and Variant A (B - A)."), theme.Palette.Text },
			{ T(TKEY("ableg_delta_neg"), "Negative values indicate Variant B is better (lower frame time)."), theme.Palette.Text },
			{ T(TKEY("ableg_delta_pos"), "Positive values indicate Variant A is better (lower frame time)."), theme.Palette.Text },
			{ T(TKEY("ableg_delta_percent"), "Percentage shows relative performance difference."), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("ableg_color_legend"), "Color Legend:"), theme.Palette.Text },
			{ T(TKEY("ableg_negative_b_better"), "  Negative (B better)"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("ableg_positive_a_better"), "  Positive (A better)"), theme.StatusPalette.Error },
			{ T(TKEY("ableg_zero_same"), "  Zero (same)"), theme.Palette.Text } }
	};

	legends.aMedian = {
		T(TKEY("col_a_median"), "A Median (ms)"),
		{ { T(TKEY("ableg_a_median_desc"), "A Median: Median frame time for Variant A (USER config)."), theme.Palette.Text },
			{ T(TKEY("ableg_median_outliers"), "Median is less sensitive to outliers than average."), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("ableg_color_vs_b_median"), "Color Legend (compared to Variant B median):"), theme.Palette.Text },
			{ T(TKEY("ableg_better_than_b"), "  Better (lower than B)"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("ableg_worse_than_b"), "  Worse (higher than B)"), theme.StatusPalette.Error },
			{ T(TKEY("ableg_same_as_b"), "  Same as B"), theme.Palette.Text } }
	};

	legends.bMedian = {
		T(TKEY("col_b_median"), "B Median (ms)"),
		{ { T(TKEY("ableg_b_median_desc"), "B Median: Median frame time for Variant B (TEST config)."), theme.Palette.Text },
			{ T(TKEY("ableg_median_outliers"), "Median is less sensitive to outliers than average."), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("ableg_color_vs_a_median"), "Color Legend (compared to Variant A median):"), theme.Palette.Text },
			{ T(TKEY("ableg_better_than_a"), "  Better (lower than A)"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("ableg_worse_than_a"), "  Worse (higher than A)"), theme.StatusPalette.Error },
			{ T(TKEY("ableg_same_as_a"), "  Same as A"), theme.Palette.Text } }
	};

	legends.medianDelta = {
		T(TKEY("col_median_delta"), "Median Delta (ms)"),
		{ { T(TKEY("ableg_median_delta_desc"), "Median Delta: Difference between Variant B and Variant A medians (B - A)."), theme.Palette.Text },
			{ T(TKEY("ableg_median_delta_neg"), "Negative values indicate Variant B is better (lower median)."), theme.Palette.Text },
			{ T(TKEY("ableg_median_delta_pos"), "Positive values indicate Variant A is better (lower median)."), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("ableg_color_legend"), "Color Legend:"), theme.Palette.Text },
			{ T(TKEY("ableg_negative_b_better"), "  Negative (B better)"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("ableg_positive_a_better"), "  Positive (A better)"), theme.StatusPalette.Error },
			{ T(TKEY("ableg_zero_same"), "  Zero (same)"), theme.Palette.Text } }
	};

	return legends;
}

/**
  * @brief Builds column configurations for the A/B test results table
  *
  * This function creates column configurations for displaying A/B test results,
  * including average and median frame times for both variants, performance deltas,
  * and color-coded indicators for better/worse performance comparisons.
  *
  * @param theme The current UI theme settings
  * @param legends The color-coded legends for tooltips
  * @return Vector of column configurations for the table
  */
std::vector<ColumnConfig> PerformanceOverlay::BuildABTestResultsTableColumns(const Menu::ThemeSettings& theme, const ABTestLegends& legends) const
{
	std::vector<ColumnConfig> columns = {
		{ legends.shaderType.header,
			[theme](const DrawCallRow& row, int) {
				ImGui::TextUnformatted(row.label.c_str());
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(row.tooltip.c_str());
						// Add FPS for Total row
						if (row.label == "Total:") {
							float fps = row.frameTime > 0.0f ? 1000.0f / row.frameTime : 0.0f;
							ImGui::Text(T(TKEY("fps_value"), "FPS: %.2f"), fps);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.label < b.label) : (a.label > b.label); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.shaderType.tooltip);
					}
				}
			} },
		{ legends.aAvg.header,
			[theme, legends](const DrawCallRow& row, int) {
				float value = row.frameTime;
				// Color A relative to B
				ImVec4 color = theme.Palette.Text;
				if (row.testFrameTime.has_value()) {
					if (value < *row.testFrameTime) {
						color = theme.StatusPalette.SuccessColor;  // A is better (lower) than B
					} else if (value > *row.testFrameTime) {
						color = theme.StatusPalette.Error;  // A is worse (higher) than B
					}
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatMilliseconds(value).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:") {
							ImGui::Text(T(TKEY("a_user_fps"), "A (USER) FPS: %.2f"), Util::CalcFPS(value));
						} else {
							Util::DrawColoredMultiLineTooltip(legends.aAvg.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.frameTime < b.frameTime) : (a.frameTime > b.frameTime); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.aAvg.tooltip);
					}
				}
			} },
		{ legends.bAvg.header,
			[theme, legends](const DrawCallRow& row, int) {
				if (!row.testFrameTime.has_value()) {
					ImGui::TextDisabled("-");
					return;
				}
				float value = *row.testFrameTime;
				// Color B relative to A
				ImVec4 color = theme.Palette.Text;
				if (value < row.frameTime) {
					color = theme.StatusPalette.SuccessColor;  // B is better (lower) than A
				} else if (value > row.frameTime) {
					color = theme.StatusPalette.Error;  // B is worse (higher) than A
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatMilliseconds(value).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:") {
							ImGui::Text(T(TKEY("b_test_fps"), "B (TEST) FPS: %.2f"), Util::CalcFPS(value));
						} else {
							Util::DrawColoredMultiLineTooltip(legends.bAvg.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				float aVal = a.testFrameTime.value_or(FLT_MAX);
				float bVal = b.testFrameTime.value_or(FLT_MAX);
				return asc ? (aVal < bVal) : (aVal > bVal);
			},
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.bAvg.tooltip);
					}
				}
			} },
		{ legends.delta.header,
			[theme, legends](const DrawCallRow& row, int) {
				if (!row.testFrameTime.has_value()) {
					ImGui::TextDisabled("-");
					return;
				}
				float delta = *row.testFrameTime - row.frameTime;
				// Color based on delta
				ImVec4 color = theme.Palette.Text;
				if (delta < 0.0f) {
					color = theme.StatusPalette.SuccessColor;  // Better performance (negative delta)
				} else if (delta > 0.0f) {
					color = theme.StatusPalette.Error;  // Worse performance (positive delta)
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatDeltaWithPercent(row.frameTime, *row.testFrameTime, PerformanceOverlay::Settings::kPercentDisplayThreshold).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.testFrameTime.has_value()) {
							// Show detailed values for rows with test data
							if (row.label == "Total:") {
								ImGui::TextUnformatted(T(TKEY("delta_b_minus_a"), "Delta (B - A):"));
								ImGui::Separator();
								ImGui::Text(T(TKEY("a_user_fps"), "A (USER) FPS: %.2f"), Util::CalcFPS(row.frameTime));
								ImGui::Text(T(TKEY("b_test_fps"), "B (TEST) FPS: %.2f"), Util::CalcFPS(*row.testFrameTime));
							} else {
								ImGui::TextUnformatted(T(TKEY("delta_b_minus_a"), "Delta (B - A):"));
								ImGui::Separator();
								ImGui::Text(T(TKEY("a_user_ms"), "A (USER): %.3f ms"), row.frameTime);
								ImGui::Text(T(TKEY("b_test_ms"), "B (TEST): %.3f ms"), *row.testFrameTime);
							}
							ImGui::Separator();
						}
						// Always show the delta legend for explanation
						Util::DrawColoredMultiLineTooltip(legends.delta.tooltip);
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				float aDelta = a.testFrameTime.value_or(0.0f) - a.frameTime;
				float bDelta = b.testFrameTime.value_or(0.0f) - b.frameTime;
				return asc ? (aDelta < bDelta) : (aDelta > bDelta);
			},
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.delta.tooltip);
					}
				}
			} },
		{ legends.aMedian.header,
			[theme, legends](const DrawCallRow& row, int) {
				float value = row.costPerCall;
				// Color A median relative to B median (stored in testCostPerCall for now)
				ImVec4 color = theme.Palette.Text;
				if (row.testCostPerCall.has_value()) {
					if (value < *row.testCostPerCall) {
						color = theme.StatusPalette.SuccessColor;  // A is better (lower) than B
					} else if (value > *row.testCostPerCall) {
						color = theme.StatusPalette.Error;  // A is worse (higher) than B
					}
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatMilliseconds(value).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:") {
							float fpsVal = Util::CalcFPS(value);
							Util::ColoredTextLines fpsTooltip{
								{ std::vformat(T(TKEY("a_user_median_fps"), "A (USER) Median FPS: {:.2f}"), std::make_format_args(fpsVal)), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) }
							};
							Util::DrawColoredMultiLineTooltip(fpsTooltip);
						} else {
							Util::DrawColoredMultiLineTooltip(legends.aMedian.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.costPerCall < b.costPerCall) : (a.costPerCall > b.costPerCall); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.aMedian.tooltip);
					}
				}
			} },
		{ legends.bMedian.header,
			[theme, legends](const DrawCallRow& row, int) {
				if (!row.testCostPerCall.has_value()) {
					ImGui::TextDisabled("-");
					return;
				}
				float value = *row.testCostPerCall;
				// Color B median relative to A median
				ImVec4 color = theme.Palette.Text;
				if (value < row.costPerCall) {
					color = theme.StatusPalette.SuccessColor;  // B is better (lower) than A
				} else if (value > row.costPerCall) {
					color = theme.StatusPalette.Error;  // B is worse (higher) than A
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				ImGui::Text("%s", Util::FormatMilliseconds(value).c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:") {
							float fpsVal = Util::CalcFPS(value);
							Util::ColoredTextLines fpsTooltip{
								{ std::vformat(T(TKEY("b_test_median_fps"), "B (TEST) Median FPS: {:.2f}"), std::make_format_args(fpsVal)), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) }
							};
							Util::DrawColoredMultiLineTooltip(fpsTooltip);
						} else {
							Util::DrawColoredMultiLineTooltip(legends.bMedian.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				float aVal = a.testCostPerCall.value_or(FLT_MAX);
				float bVal = b.testCostPerCall.value_or(FLT_MAX);
				return asc ? (aVal < bVal) : (aVal > bVal);
			},
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.bMedian.tooltip);
					}
				}
			} },
		{ legends.medianDelta.header,
			[theme, legends](const DrawCallRow& row, int) {
				if (!row.testCostPerCall.has_value()) {
					ImGui::TextDisabled("-");
					return;
				}
				float delta = *row.testCostPerCall - row.costPerCall;
				// Color based on delta
				ImVec4 color = theme.Palette.Text;
				if (delta < 0.0f) {
					color = theme.StatusPalette.SuccessColor;  // Better performance (negative delta)
				} else if (delta > 0.0f) {
					color = theme.StatusPalette.Error;  // Worse performance (positive delta)
				}
				ImGui::PushStyleColor(ImGuiCol_Text, color);
				std::string deltaStr = (delta > 0.0f) ? "+" + Util::FormatMilliseconds(delta) : Util::FormatMilliseconds(delta);
				ImGui::Text("%s", deltaStr.c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.label == "Total:" && row.testCostPerCall.has_value()) {
							float aMedianFps = Util::CalcFPS(row.costPerCall);
							float bMedianFps = Util::CalcFPS(*row.testCostPerCall);
							Util::ColoredTextLines fpsTooltip{
								{ T(TKEY("median_delta_b_minus_a"), "Median Delta (B - A):"), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ "", ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ std::vformat(T(TKEY("a_user_median_fps"), "A (USER) Median FPS: {:.2f}"), std::make_format_args(aMedianFps)), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ std::vformat(T(TKEY("b_test_median_fps"), "B (TEST) Median FPS: {:.2f}"), std::make_format_args(bMedianFps)), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ "", ImVec4(1.0f, 1.0f, 1.0f, 1.0f) },
								{ T(TKEY("ableg_median_outliers"), "Median is less sensitive to outliers than average."), ImVec4(1.0f, 1.0f, 1.0f, 1.0f) }
							};
							Util::DrawColoredMultiLineTooltip(fpsTooltip);
						} else {
							Util::DrawColoredMultiLineTooltip(legends.medianDelta.tooltip);
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				float aDelta = a.testCostPerCall.value_or(0.0f) - a.costPerCall;
				float bDelta = b.testCostPerCall.value_or(0.0f) - b.costPerCall;
				return asc ? (aDelta < bDelta) : (aDelta > bDelta);
			},
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.medianDelta.tooltip);
					}
				}
			} }
	};

	return columns;
}

/**
 * @brief Draws the benchmark table: the finished runs, the comparison running now and everything still queued.
 *
 * The delta is variant B (the change) minus variant A (the settings as they were): frame time on flat, application GPU
 * time in VR, where the frame rate follows the display. A delta inside its uncertainty reads as no measurable change.
 *
 * @param editable Adds a remove button to each row that is still in the queue; the Benchmark tab passes true, the overlay false.
 */
void PerformanceOverlay::DrawABRunSummary(bool editable)
{
	auto* abTestingManager = ABTestingManager::GetSingleton();
	const std::vector<ABBenchmarkRow> rows = abTestingManager->GetBenchmarkRows();
	if (rows.empty())
		return;

	const bool removable = editable && !abTestingManager->IsComparisonRunning();
	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
	const auto verdictText = [](const ABBenchmarkRow& row) -> std::string {
		const auto& run = row.result;
		if (row.status == ABBenchmarkRow::Status::Queued)
			return T(TKEY("status_queued"), "Queued");
		if (row.status == ABBenchmarkRow::Status::Running)
			return T(TKEY("status_running"), "Running...");
		if (!run.comparison.valid)
			return run.note;
		if (run.comparison.headroomOnly)
			return run.comparison.verdict == ABVerdict::Faster ? T(TKEY("verdict_faster_gpu"), "Faster on GPU only (frame rate unchanged)") :
			                                                     T(TKEY("verdict_slower_gpu"), "Slower on GPU only (frame rate unchanged)");
		switch (run.comparison.verdict) {
		case ABVerdict::Faster:
			return T(TKEY("verdict_faster"), "Faster");
		case ABVerdict::Slower:
			return T(TKEY("verdict_slower"), "Slower");
		default:
			return T(TKEY("verdict_no_change"), "No measurable change");
		}
	};
	const auto fpsText = [](const ABBenchmarkRow& row) -> std::string {
		const auto& frame = row.result.comparison.frame;
		if (!frame.valid || frame.meanAMs <= 0.0f || frame.meanBMs <= 0.0f)
			return {};
		return std::format("{:.1f} -> {:.1f}", 1000.0f / frame.meanAMs, 1000.0f / frame.meanBMs);
	};
	const auto frameText = [](const ABBenchmarkRow& row) -> std::string {
		const auto& frame = row.result.comparison.frame;
		return frame.valid ? std::format("{:+.2f} +/- {:.2f}", frame.deltaMs, frame.uncertaintyMs) : std::string{};
	};
	const auto gpuText = [](const ABBenchmarkRow& row) -> std::string {
		const auto& comparison = row.result.comparison;
		return comparison.valid ? std::format("{:+.2f} +/- {:.2f}", comparison.deltaMs, comparison.uncertaintyMs) : std::string{};
	};

	using Row = ABBenchmarkRow;
	std::vector<std::string> headers = {
		T(TKEY("run_col_change"), "Change"),
		T(TKEY("run_col_fps"), "FPS"),
		T(TKEY("run_col_frame"), "Frame time (ms)"),
		T(TKEY("run_col_gpu"), "GPU (ms)"),
		T(TKEY("run_col_verdict"), "Verdict"),
	};
	std::vector<std::function<bool(const Row&, const Row&, bool)>> sorters = {
		[](const Row& a, const Row& b, bool ascending) { return ascending ? a.result.label < b.result.label : a.result.label > b.result.label; },
		[](const Row& a, const Row& b, bool ascending) {
			const auto baselineFps = [](const Row& row) {
				const auto& frame = row.result.comparison.frame;
				return frame.valid && frame.meanAMs > 0.0f ? 1000.0f / frame.meanAMs : 0.0f;
			};
			return ascending ? baselineFps(a) < baselineFps(b) : baselineFps(a) > baselineFps(b);
		},
		[](const Row& a, const Row& b, bool ascending) { return ascending ? a.result.comparison.frame.deltaMs < b.result.comparison.frame.deltaMs : a.result.comparison.frame.deltaMs > b.result.comparison.frame.deltaMs; },
		[](const Row& a, const Row& b, bool ascending) { return ascending ? a.result.comparison.deltaMs < b.result.comparison.deltaMs : a.result.comparison.deltaMs > b.result.comparison.deltaMs; },
		[&](const Row& a, const Row& b, bool ascending) { return ascending ? verdictText(a) < verdictText(b) : verdictText(a) > verdictText(b); },
	};
	if (editable) {
		headers.emplace_back();
		sorters.push_back([](const Row&, const Row&, bool) { return false; });
	}

	std::string removed;
	static std::string filterText[2];
	static int searchColumn[2] = { 0, 0 };
	const size_t filterSlot = editable ? 1 : 0;  // The tab and the overlay can be visible in one frame, and only the tab has the remove column.
	ImGui::TextUnformatted(T(TKEY("run_summary_title"), "Comparison results"));
	Util::ShowFilteredStringTableCustom<Row>(
		"ABRunSummaryTable", headers, rows, 2, true, sorters,
		[&](int, int column, const Row& row, const std::string&) {
			const auto& run = row.result;
			switch (column) {
			case 0:
				ImGui::TextUnformatted(run.label.c_str());
				break;
			case 1:
				ImGui::TextUnformatted(fpsText(row).c_str());
				break;
			case 2:
				ImGui::TextUnformatted(frameText(row).c_str());
				break;
			case 3:
				ImGui::TextUnformatted(gpuText(row).c_str());
				break;
			case 4:
				{
					const bool finished = row.status == ABBenchmarkRow::Status::Done || row.status == ABBenchmarkRow::Status::Skipped;
					ImVec4 color = ImGui::GetStyleColorVec4(ImGuiCol_Text);
					if (finished) {
						if (!run.comparison.valid)
							color = palette.Warning;
						else if (run.comparison.verdict == ABVerdict::Faster)
							color = palette.SuccessColor;
						else if (run.comparison.verdict == ABVerdict::Slower)
							color = palette.Error;
					}
					ImGui::TextColored(color, "%s", verdictText(row).c_str());
				}
				break;
			default:
				if (removable && !row.key.empty()) {
					ImGui::PushID(row.key.c_str());
					if (ImGui::SmallButton("x"))
						removed = row.key;
					ImGui::PopID();
				}
			}
		},
		filterText[filterSlot], searchColumn[filterSlot],
		[&](const Row& row) {
			std::vector<std::string> fields{ row.result.label, fpsText(row), frameText(row), gpuText(row), verdictText(row) };
			if (editable)
				fields.emplace_back();
			return fields;
		},
		false, { .trailingFixedColumn = editable, .autoFitOnFirstShow = true });
	if (!removed.empty())
		abTestingManager->Unqueue(removed);
	ImGui::TextDisabled("%s", T(TKEY("run_summary_note"), "Frame time and FPS are the headline on flat; in VR the frame rate is locked to the display, so the verdict follows GPU time. A change inside its uncertainty is no measurable change."));
	ImGui::Separator();
}

/**
  * @brief Draws the A/B testing section of the performance overlay
  *
  * This function handles all A/B testing related UI including:
  * - A/B test state management and data collection
  * - Display of aggregated A/B test results
  * - Settings difference comparison table
  * - A/B test controls (clear results, show/hide settings diff)
  *
  * @param allRows The current draw call rows for data collection
  */
void PerformanceOverlay::DrawABTestSection(const std::vector<DrawCallRow>&)
{
	auto* menu = Menu::GetSingleton();
	auto* abTestingManager = ABTestingManager::GetSingleton();
	auto& aggregator = abTestingManager->GetAggregator();

	this->DrawABRunSummary(false);

	// Display A/B test results if available
	if (aggregator.HasResults()) {
		this->DrawABTestResultsTable();
		ImGui::Separator();
		// --- A/B Results Controls ---
		static bool showSettingsDiff = false;
		ImGui::BeginGroup();
		if (Util::Button(showSettingsDiff ? T(TKEY("hide_settings_diff"), "Hide Settings Diff") : T(TKEY("show_settings_diff"), "Show Settings Diff"))) {
			showSettingsDiff = !showSettingsDiff;
		}
		ImGui::SameLine();
		if (Util::Button(T(TKEY("clear_abtest_results"), "Clear A/B Test Results"))) {
			aggregator.Clear();
			abTestingManager->ClearRunResults();
			this->settingsDiff.clear();
			this->settingsDiffRun.reset();
			showSettingsDiff = false;
			// Also clear cached snapshots so diff does not linger after user opts to clear
			if (abTestingManager) {
				abTestingManager->ClearCachedSnapshots();
			}
			ImGui::EndGroup();
			ImGui::Separator();
			return;
		}
		ImGui::EndGroup();
		// --- Settings diff section (inline, toggled) ---
		if (showSettingsDiff) {
			if (this->settingsDiffRun != abTestingManager->GetRunCount()) {
				// Diff the in-memory snapshots ABTestingManager keeps of both configs
				if (abTestingManager && abTestingManager->HasCachedSnapshots())
					this->settingsDiff = abTestingManager->GetConfigDiffEntries();
				else
					this->settingsDiff.clear();
				this->settingsDiffRun = abTestingManager->GetRunCount();
			}
			ImGui::TextUnformatted(T(TKEY("diff_header"), "Differences between USER (A) and TEST (B) configs:"));
			if (this->settingsDiff.empty()) {
				ImGui::TextUnformatted(T(TKEY("diff_none"), "No setting changes detected between USER (A) and TEST (B) configs."));
			} else if (ImGui::BeginTable("ABSettingsDiffTable", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Sortable)) {
				ImGui::TableSetupColumn(T(TKEY("col_setting_path"), "Setting Path"), ImGuiTableColumnFlags_DefaultSort);
				ImGui::TableSetupColumn(T(TKEY("col_a_value"), "A Value"));
				ImGui::TableSetupColumn(T(TKEY("col_b_value"), "B Value"));
				ImGui::TableHeadersRow();

				// Determine which variant performed better based on Total row
				bool variantABetter = false;
				bool variantBBetter = false;
				auto results = aggregator.GetAggregatedResults();
				for (const auto& stat : results) {
					auto maybeSpecialType = magic_enum::enum_cast<SpecialShaderType>(stat.shaderType);
					if (maybeSpecialType.has_value() && *maybeSpecialType == SpecialShaderType::Total) {  // Total row
						if (stat.meanA < stat.meanB) {
							variantABetter = true;  // A has lower frame time (better)
						} else if (stat.meanB < stat.meanA) {
							variantBBetter = true;  // B has lower frame time (better)
						}
						break;
					}
				}

				// Get theme for color coding
				const auto& theme = menu->GetTheme();

				// Sort the settings diff if needed
				std::vector<SettingsDiffEntry> sortedDiff = this->settingsDiff;
				for (auto& entry : sortedDiff) {
					entry.path = ABTestingManager::GetSettingsPathDisplayName(entry.path);
				}
				static const std::vector<Util::TableRowSortFunc<SettingsDiffEntry>> diffSorts = {
					[](const SettingsDiffEntry& a, const SettingsDiffEntry& b, bool asc) { return asc ? (a.path < b.path) : (a.path > b.path); },
					[](const SettingsDiffEntry& a, const SettingsDiffEntry& b, bool asc) { return asc ? (a.aValue < b.aValue) : (a.aValue > b.aValue); },
					[](const SettingsDiffEntry& a, const SettingsDiffEntry& b, bool asc) { return asc ? (a.bValue < b.bValue) : (a.bValue > b.bValue); },
				};
				Util::SortTableRows(sortedDiff, Util::ReadTableSortSpec(0, true), diffSorts);
				for (const auto& entry : sortedDiff) {
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::TextUnformatted(entry.path.c_str());
					// Only show the path as text, no custom tooltip guessing
					ImGui::TableSetColumnIndex(1);
					// Color A value based on performance
					if (variantABetter) {
						ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.SuccessColor);
						ImGui::TextUnformatted(entry.aValue.c_str());
						ImGui::PopStyleColor();
					} else if (variantBBetter) {
						ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.Error);
						ImGui::TextUnformatted(entry.aValue.c_str());
						ImGui::PopStyleColor();
					} else {
						ImGui::TextUnformatted(entry.aValue.c_str());
					}
					ImGui::TableSetColumnIndex(2);
					// Color B value based on performance
					if (variantBBetter) {
						ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.SuccessColor);
						ImGui::TextUnformatted(entry.bValue.c_str());
						ImGui::PopStyleColor();
					} else if (variantABetter) {
						ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.Error);
						ImGui::TextUnformatted(entry.bValue.c_str());
						ImGui::PopStyleColor();
					} else {
						ImGui::TextUnformatted(entry.bValue.c_str());
					}
				}
				ImGui::EndTable();
			}
			ImGui::Separator();
		}
	}
}
// ============================================================================
// TABLE BUILDING AND RENDERING FUNCTIONS
// ============================================================================

// Private helper for table rendering
void PerformanceOverlay::DrawDrawCallsTable(const std::vector<DrawCallRow>& mainRows, const std::vector<DrawCallRow>& summaryRows)
{
	static bool clearTestDataRequested = false;
	auto& overlay = globals::features::performanceOverlay;
	auto* menu = Menu::GetSingleton();
	const auto& theme = menu->GetTheme();

	// Capture test data and handle clear button
	overlay.CaptureTestData();
	bool anyTestData = !overlay.testData.empty();
	if (anyTestData) {
		if (Util::Button(T(TKEY("clear_test_data"), "Clear Test Data"))) {
			clearTestDataRequested = true;
		}
	}

	// Build legends and column configurations
	auto legends = overlay.BuildDrawCallLegends(theme, anyTestData);
	auto columns = overlay.BuildDrawCallTableColumns(theme, legends, anyTestData);

	// Build sorters
	std::vector<std::function<bool(const DrawCallRow&, const DrawCallRow&, bool)>> sorters;
	for (const auto& col : columns) sorters.push_back(col.sortFunc);

	// Create non-const copies for the table function
	std::vector<DrawCallRow> mainRowsCopy = mainRows;
	std::vector<DrawCallRow> summaryRowsCopy = summaryRows;

	// Create table row handler
	auto rowHandler = overlay.CreateTableRowHandler(columns);

	// Render the table
	Util::ShowSortedStringTableCustom<DrawCallRow>(
		"DrawCallOverlayTable",
		[&columns]() { std::vector<std::string> h; for (const auto& c : columns) h.push_back(c.header); return h; }(),
		mainRowsCopy,
		0,     // Default sort column (Shader Type)
		true,  // Default ascending
		sorters,
		rowHandler,
		summaryRowsCopy,
		ImVec2(0.0f, 0.0f),
		false,
		ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_PadOuterX);

	// Handle clear test data request
	if (clearTestDataRequested) {
		overlay.ClearTestData();
		clearTestDataRequested = false;
	}
}

DrawCallLegends PerformanceOverlay::BuildDrawCallLegends(const Menu::ThemeSettings& theme, bool anyTestData) const
{
	(void)anyTestData;
	DrawCallLegends legends;

	legends.shaderType = {
		T(TKEY("col_shader_type"), "Shader Type"),
		{ { T(TKEY("dcleg_shader_type_desc"), "Shader Type: The type of shader being measured."), theme.Palette.Text },
			{ T(TKEY("dcleg_shader_type_toggle"), "Click to toggle shader on/off for performance testing."), theme.Palette.Text } }
	};

	legends.drawCalls = {
		T(TKEY("col_draw_calls"), "Draw Calls"),
		{ { T(TKEY("dcleg_draw_calls_desc"), "Draw Calls: Number of draw calls for this shader type in the current frame."), theme.Palette.Text } }
	};

	legends.frameTime = {
		T(TKEY("col_frame_time"), "Frame Time (%)"),
		{ { GetTestDataTooltip(), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("dcleg_perf_color_ms"), "Performance Color Legend (ms):"), theme.Palette.Text },
			{ T(TKEY("dcleg_ft_good"), "  <= 2 ms"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("dcleg_ft_warn"), "  > 2 ms and <= 5 ms"), theme.StatusPalette.Warning },
			{ T(TKEY("dcleg_ft_bad"), "  > 5 ms"), theme.StatusPalette.Error } }
	};

	legends.costPerCall = {
		T(TKEY("col_cost_per_call"), "Cost/Call"),
		{ { T(TKEY("dcleg_cost_per_call_desc"), "Cost/Call: Average time per draw call for this shader type."), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("dcleg_color_ms_call"), "Color Legend (ms/call):"), theme.Palette.Text },
			{ T(TKEY("dcleg_cpc_good"), "  <= 0.05 ms/call"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("dcleg_cpc_warn"), "  > 0.05 ms and <= 0.2 ms/call"), theme.StatusPalette.Warning },
			{ T(TKEY("dcleg_cpc_bad"), "  > 0.2 ms/call"), theme.StatusPalette.Error } }
	};

	legends.testFrameTime = {
		T(TKEY("col_test_frame_time"), "Test Frame Time (%)"),
		{ { GetTestDataTooltip(), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("dcleg_color_vs_live"), "Color Legend (compared to live data):"), theme.Palette.Text },
			{ T(TKEY("dcleg_better_than_live"), "  Better (lower than live)"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("dcleg_worse_than_live"), "  Worse (higher than live)"), theme.StatusPalette.Error },
			{ T(TKEY("dcleg_same_as_live"), "  Same as live"), theme.Palette.Text } }
	};

	legends.testCostPerCall = {
		T(TKEY("col_test_cost_per_call"), "Test Cost/Call"),
		{ { GetTestDataTooltip(), theme.Palette.Text },
			{ "", theme.Palette.Text },
			{ T(TKEY("dcleg_color_vs_live"), "Color Legend (compared to live data):"), theme.Palette.Text },
			{ T(TKEY("dcleg_better_than_live"), "  Better (lower than live)"), theme.StatusPalette.SuccessColor },
			{ T(TKEY("dcleg_worse_than_live"), "  Worse (higher than live)"), theme.StatusPalette.Error },
			{ T(TKEY("dcleg_same_as_live"), "  Same as live"), theme.Palette.Text } }
	};

	return legends;
}

std::vector<ColumnConfig> PerformanceOverlay::BuildDrawCallTableColumns(const Menu::ThemeSettings& theme, const DrawCallLegends& legends, bool anyTestData)
{
	// Build column configurations
	std::vector<ColumnConfig> columns = {
		{ legends.shaderType.header,
			[theme, this](const DrawCallRow& row, int) {
				if (!row.enabled)
					ImGui::PushStyleColor(ImGuiCol_Text, theme.StatusPalette.Disable);
				bool wasEnabled = row.enabled;
				if (Util::Selectable(row.label.c_str(), false)) {
					auto maybeType = magic_enum::enum_cast<RE::BSShader::Type>(row.shaderType);
					if (maybeType.has_value()) {
						auto classIndex = magic_enum::enum_integer(*maybeType) - 1;
						if (classIndex >= 0 && classIndex < magic_enum::enum_integer(RE::BSShader::Type::Total) - 1) {
							HandleShaderToggle(row, wasEnabled);
						}
					}
				}
				if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(row.tooltip.c_str());
					}
				}
				if (!row.enabled)
					ImGui::PopStyleColor();
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.label < b.label) : (a.label > b.label); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.shaderType.tooltip);
					}
				}
			} },
		{ legends.drawCalls.header,
			[](const DrawCallRow& row, int) {
				if (row.drawCalls == kDrawCallsNotApplicable) {
					ImGui::TextDisabled("-");
				} else {
					ImGui::Text("%d", row.drawCalls);
				}
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						if (row.drawCalls == kDrawCallsNotApplicable) {
							ImGui::TextUnformatted(T(TKEY("draw_calls_na"), "Draw Calls: Not applicable for unmeasured GPU time."));
						} else {
							ImGui::TextUnformatted(T(TKEY("dcleg_draw_calls_desc"), "Draw Calls: Number of draw calls for this shader type in the current frame."));
						}
					}
				}
			},
			[](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.drawCalls < b.drawCalls) : (a.drawCalls > b.drawCalls); },
			[legends]() {
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						Util::DrawColoredMultiLineTooltip(legends.drawCalls.tooltip);
					}
				}
			} }
	};

	columns.push_back(ColumnConfig{
		legends.frameTime.header,
		MakeMetricColumn(theme, [](const DrawCallRow& row) { return row.frameTime; }, [](const auto& theme, float value, const DrawCallRow& row) {
			if (magic_enum::enum_cast<SpecialShaderType>(row.shaderType).has_value()) {
				return theme.Palette.Text;
			}
			return Util::GetThresholdColor(value, PerformanceOverlay::Settings::kFrameTimeGoodThreshold, PerformanceOverlay::Settings::kFrameTimeWarningThreshold, theme.StatusPalette.SuccessColor, theme.StatusPalette.Warning, theme.StatusPalette.Error); }, [](float /*value*/, const DrawCallRow& row) { return Util::FormatMilliseconds(row.frameTime) + " (" + Util::FormatPercent(row.percent) + ")"; }, legends.frameTime.tooltip), [](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.percent < b.percent) : (a.percent > b.percent); }, [legends]() {
			 if (ImGui::IsItemHovered()) {
				 if (auto _tt = Util::HoverTooltipWrapper()) {
					 Util::DrawColoredMultiLineTooltip(legends.frameTime.tooltip);
				 }
			 } } });

	columns.push_back(ColumnConfig{
		legends.costPerCall.header,
		MakeMetricColumn(theme, [](const DrawCallRow& row) { return row.costPerCall; }, [](const auto& theme, float value, const DrawCallRow& row) {
			if (magic_enum::enum_cast<SpecialShaderType>(row.shaderType).has_value()) {
				return theme.Palette.Text;
			}
			return Util::GetThresholdColor(value, PerformanceOverlay::Settings::kCostPerCallGoodThreshold, PerformanceOverlay::Settings::kCostPerCallWarningThreshold, theme.StatusPalette.SuccessColor, theme.StatusPalette.Warning, theme.StatusPalette.Error); }, [](float value, const DrawCallRow&) { return (value < PerformanceOverlay::Settings::kMicrosecondThreshold && value > 0.0f) ? Util::FormatMicroseconds(value * 1000.0f) : Util::FormatMilliseconds(value); }, legends.costPerCall.tooltip), [](const DrawCallRow& a, const DrawCallRow& b, bool asc) { return asc ? (a.costPerCall < b.costPerCall) : (a.costPerCall > b.costPerCall); }, [legends]() {
			 if (ImGui::IsItemHovered()) {
				 if (auto _tt = Util::HoverTooltipWrapper()) {
					 Util::DrawColoredMultiLineTooltip(legends.costPerCall.tooltip);
				 }
			 } } });

	// Add test columns if present
	if (anyTestData) {
		columns.push_back(ColumnConfig{
			legends.testFrameTime.header,
			MakeMetricColumn(theme, [](const DrawCallRow& row) { return row.testFrameTime; }, [](const auto& theme, float value, const DrawCallRow& row) {
					 if (value < row.frameTime)
						 return theme.StatusPalette.SuccessColor;
					 if (value > row.frameTime)
						 return theme.StatusPalette.Error;
					 return theme.Palette.Text; }, [this](float value, const DrawCallRow& row) { return Util::FormatMilliseconds(value) + " (" + Util::FormatPercent(testData[row.shaderType].percent) + ")"; }, legends.testFrameTime.tooltip), [](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				 float aVal = a.testFrameTime.value_or(FLT_MAX);
				 float bVal = b.testFrameTime.value_or(FLT_MAX);
				 return asc ? (aVal < bVal) : (aVal > bVal); }, [legends]() {
				 if (ImGui::IsItemHovered()) {
					 if (auto _tt = Util::HoverTooltipWrapper()) {
						 Util::DrawColoredMultiLineTooltip(legends.testFrameTime.tooltip);
					 }
				 } } });

		columns.push_back(ColumnConfig{
			legends.testCostPerCall.header,
			MakeMetricColumn(theme, [](const DrawCallRow& row) { return row.testCostPerCall; }, [](const auto& theme, float value, const DrawCallRow& row) {
					 if (value < row.costPerCall)
						 return theme.StatusPalette.SuccessColor;
					 if (value > row.costPerCall)
						 return theme.StatusPalette.Error;
					 return theme.Palette.Text; }, [](float value, const DrawCallRow&) { return (value < PerformanceOverlay::Settings::kMicrosecondThreshold && value > 0.0f) ? Util::FormatMicroseconds(value * 1000.0f) : Util::FormatMilliseconds(value); }, legends.testCostPerCall.tooltip), [](const DrawCallRow& a, const DrawCallRow& b, bool asc) {
				 float aVal = a.testCostPerCall.value_or(FLT_MAX);
				 float bVal = b.testCostPerCall.value_or(FLT_MAX);
				 return asc ? (aVal < bVal) : (aVal > bVal); }, [legends]() {
				 if (ImGui::IsItemHovered()) {
					 if (auto _tt = Util::HoverTooltipWrapper()) {
						 Util::DrawColoredMultiLineTooltip(legends.testCostPerCall.tooltip);
					 }
				 } } });
	}

	return columns;
}

std::pair<std::vector<DrawCallRow>, std::vector<DrawCallRow>> PerformanceOverlay::BuildDrawCallRows() const
{
	std::vector<DrawCallRow> mainRows;
	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;

	globals::state->ForEachShaderTypeWithMetrics([&mainRows, &measuredSum, this](auto type, int typeIndex, float drawCalls, float frameTime, float percent, float costPerCall) {
		bool enabled = globals::state->enabledClasses[typeIndex - 1];
		std::optional<float> testFrameTime, testCostPerCall;
		auto it = this->testData.find(typeIndex);
		if (it != this->testData.end()) {
			testFrameTime = it->second.frameTime;
			testCostPerCall = it->second.costPerCall;
		}
		std::string label = std::string(magic_enum::enum_name(type)) + ":";
		std::string tooltip = GetShaderTypeTooltip(type);
		mainRows.push_back({ label, typeIndex, static_cast<int>(drawCalls), frameTime, percent, costPerCall, tooltip, enabled, testFrameTime, testCostPerCall });
		measuredSum += frameTime;
	});

	const float totalCostPerCall = Util::CalculateCostPerCall(smoothedFrameTime, globals::state->GetTotalSmoothedDrawCalls());

	// Requesting here (not just from the ShowCSPasses row) keeps the "Other"
	// bucket below from overstating by the un-subtracted CS-passes cost when
	// draw calls are shown without the separate CS-passes row also visible.
	if (this->settings.ShowDrawCalls)
		globals::profiler->RequestCapture(Profiler::CaptureMode::GPU);
	const float csPassesTime = GetCSPassesTime();
	float csPercent = smoothedFrameTime > 0.0f ? (csPassesTime / smoothedFrameTime) * 100.0f : 0.0f;
	float remainingUnattributedTime = std::max(0.0f, Util::CalculateOtherFrameTime(smoothedFrameTime, measuredSum) - csPassesTime);
	float presentTime = CalculatePresentTime(remainingUnattributedTime);
	float presentPercent = smoothedFrameTime > 0.0f ? (presentTime / smoothedFrameTime) * 100.0f : 0.0f;
	float remainingOtherTime = std::max(0.0f, remainingUnattributedTime - presentTime);
	float remainingOtherPercent = smoothedFrameTime > 0.0f ? (remainingOtherTime / smoothedFrameTime) * 100.0f : 0.0f;

	std::optional<float> otherTestFrameTime, otherTestCostPerCall, totalTestFrameTime, totalTestCostPerCall;
	auto itOther = this->testData.find(magic_enum::enum_integer(SpecialShaderType::Other));
	if (itOther != this->testData.end()) {
		otherTestFrameTime = itOther->second.frameTime;
		otherTestCostPerCall = itOther->second.costPerCall;
	}
	auto itTotal = this->testData.find(magic_enum::enum_integer(SpecialShaderType::Total));
	if (itTotal != this->testData.end()) {
		totalTestFrameTime = itTotal->second.frameTime;
		totalTestCostPerCall = itTotal->second.costPerCall;
	}
	DrawCallRow csPassesRow = {
		T(TKEY("cs_passes"), "OS Passes:"), magic_enum::enum_integer(SpecialShaderType::CSPasses), kDrawCallsNotApplicable, csPassesTime, csPercent,
		0.0f,
		std::string(T(TKEY("tip_cs_passes"), "GPU time spent in {brand} compute passes (profiled).")),
		true, std::nullopt, std::nullopt
	};
	DrawCallRow presentRow = {
		T(TKEY("present"), "Present:"), magic_enum::enum_integer(SpecialShaderType::Present), kDrawCallsNotApplicable, presentTime, presentPercent,
		0.0f,
		std::string(T(TKEY("tip_present"), "CPU time spent waiting inside the swap chain Present call. Capped at the frame time not attributed to shader types, so it can read lower than the measured wait.")),
		true, std::nullopt, std::nullopt
	};
	DrawCallRow otherRow = {
		"Other:", magic_enum::enum_integer(SpecialShaderType::Other), kDrawCallsNotApplicable, remainingOtherTime, remainingOtherPercent,
		0.0f,
		std::string(T(TKEY("tip_misc"), "Frame time not attributed to any measured shader type, {brand} compute pass or Present. This includes UI, post-processing, engine work, and any GPU activity not directly measured.")),
		true, otherTestFrameTime, otherTestCostPerCall
	};
	float totalFrameTime = smoothedFrameTime;
	float totalPercent = 100.0f;

	DrawCallRow totalRow = {
		"Total:", magic_enum::enum_integer(SpecialShaderType::Total), static_cast<int>(globals::state->GetTotalSmoothedDrawCalls()), totalFrameTime, totalPercent,
		totalCostPerCall,
		std::string(T(TKEY("tip_total"), "Total frame time.")),
		true, totalTestFrameTime, totalTestCostPerCall
	};
	std::vector<DrawCallRow> summaryRows;
	summaryRows.push_back(csPassesRow);
	summaryRows.push_back(presentRow);
	summaryRows.push_back(otherRow);
	summaryRows.push_back(totalRow);
	return { mainRows, summaryRows };
}

/**
  * @brief Creates a table row handler for the draw calls table
  *
  * This function creates a lambda that handles rendering individual table rows,
  * including special handling for summary rows (Total, Other) and normal shader
  * type rows. It ensures proper tooltip display and click handling for each row type.
  *
  * @param columns The column configurations for the table
  * @param overlay Pointer to the performance overlay instance
  * @return Function that handles row rendering and interaction
  */
std::function<void(int, int, const DrawCallRow&)> PerformanceOverlay::CreateTableRowHandler(const std::vector<ColumnConfig>& columns)
{
	return [&columns, this](int rowIdx, int colIdx, const DrawCallRow& row) {
		(void)rowIdx;
		// Special handling for summary rows
		if ((row.label == "Total:" || row.label == "Other:") && colIdx == 0) {
			if (row.label == "Total:") {
				if (Util::Selectable(row.label.c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
					HandleTotalRowToggle();
				}
				if (ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(row.tooltip.c_str());
						float _fps = row.frameTime > 0.0f ? 1000.0f / row.frameTime : 0.0f;
						ImGui::Text(T(TKEY("fps_value"), "FPS: %.2f"), _fps);
					}
				}
			} else if (row.label == "Other:") {
				ImGui::TextUnformatted(row.label.c_str());
				if (!row.tooltip.empty() && ImGui::IsItemHovered()) {
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(row.tooltip.c_str());
					}
				}
			}
		} else if (row.label == "Total:" || row.label == "Other:") {
			// No tooltip for summary rows in non-label columns
			columns[colIdx].cellRender(row, colIdx);
		} else {
			// Normal row: ensure tooltips never modify cell content
			columns[colIdx].cellRender(row, colIdx);
		}
	};
}
// ============================================================================
// EVENT HANDLING FUNCTIONS
// ============================================================================

/**
  * @brief Handles shader type toggle functionality
  *
  * This function processes user clicks on shader type rows in the performance table.
  * When a shader is disabled, it captures the current performance data as test data
  * for comparison. This allows users to see the performance impact of disabling
  * specific shader types.
  *
  * @param row The draw call row that was clicked
  * @param wasEnabled Whether the shader was enabled before the click
  */
void PerformanceOverlay::HandleShaderToggle(const DrawCallRow& row, bool wasEnabled)
{
	auto maybeType = magic_enum::enum_cast<RE::BSShader::Type>(row.shaderType);
	if (!maybeType.has_value()) {
		return;
	}

	auto classIndex = magic_enum::enum_integer(*maybeType) - 1;
	if (classIndex < 0 || classIndex >= magic_enum::enum_integer(RE::BSShader::Type::Total) - 1) {
		return;
	}

	bool isDisabling = wasEnabled;
	float prevFrameTime = row.frameTime;
	float prevCostPerCall = row.costPerCall;

	// Capture live data for Total and Other before toggling
	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;
	globals::state->ForEachShaderTypeWithMetrics([&measuredSum]([[maybe_unused]] auto type, [[maybe_unused]] int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, [[maybe_unused]] float percent, [[maybe_unused]] float costPerCall) {
		measuredSum += frameTime;
	});
	auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);

	// Toggle the shader
	globals::state->enabledClasses[classIndex] = !wasEnabled;

	if (isDisabling) {
		// Save the last live value before disabling
		this->UpdateShaderTestData(row.shaderType, prevFrameTime, prevCostPerCall);
		// Save Total and Other test data as well
		this->testData[magic_enum::enum_integer(SpecialShaderType::Total)] = { smoothedFrameTime, totalCostPerCall, 100.0f };
		this->testData[magic_enum::enum_integer(SpecialShaderType::Other)] = { otherFrameTime, 0.0f, otherPercent };
		this->testDataSource = TestDataSource::ManualShaderToggle;
		QueryPerformanceCounter(&this->testDataLastUpdated);
	}
}

/**
  * @brief Handles the Total row toggle functionality
  *
  * This function processes clicks on the Total row in the performance table.
  * It toggles all shader types on/off simultaneously, allowing users to quickly
  * enable or disable all shaders for performance testing.
  */
void PerformanceOverlay::HandleTotalRowToggle()
{
	bool anyDisabled = false;
	globals::state->ForEachShaderTypeWithIndex([&anyDisabled]([[maybe_unused]] auto type, int classIndex) {
		if (!globals::state->enabledClasses[classIndex]) {
			anyDisabled = true;
		}
	});
	globals::state->ForEachShaderTypeWithIndex([&anyDisabled]([[maybe_unused]] auto type, int classIndex) {
		globals::state->enabledClasses[classIndex] = anyDisabled;
	});

	// Update test data and timestamp for manual toggling (not just A/B test mode)
	auto* abTestingManager = ABTestingManager::GetSingleton();
	bool abTest = abTestingManager && abTestingManager->IsEnabled() && abTestingManager->IsUsingTestConfig();
	if (abTest) {
		this->UpdateAllShaderTestData();
	} else {
		// Manual toggle: update test data and timestamp
		float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
		float measuredSum = 0.0f;
		globals::state->ForEachShaderTypeWithMetrics([&measuredSum]([[maybe_unused]] auto type, [[maybe_unused]] int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, [[maybe_unused]] float percent, [[maybe_unused]] float costPerCall) {
			measuredSum += frameTime;
		});
		auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
		this->testData[magic_enum::enum_integer(SpecialShaderType::Total)] = { smoothedFrameTime, totalCostPerCall, 100.0f };
		this->testData[magic_enum::enum_integer(SpecialShaderType::Other)] = { otherFrameTime, 0.0f, otherPercent };
		this->testDataSource = TestDataSource::ManualShaderToggle;
		QueryPerformanceCounter(&this->testDataLastUpdated);
	}
}
// ============================================================================
// TEST DATA MANAGEMENT FUNCTIONS
// ============================================================================

// Static test data state

// Implement static member functions
/**
  * @brief Updates test data for a specific shader type during manual shader toggling
  *
  * This function captures performance data for a shader type when it's manually disabled,
  * allowing users to compare performance with/without specific shaders enabled.
  *
  * @param shaderType The shader type index to update test data for
  * @param frameTime The frame time contribution of this shader type (ms)
  * @param costPerCall The cost per draw call for this shader type (ms/call)
  *
  * @note This function also updates the Total and Other summary rows to maintain
  *       consistency with the current performance state
  */
void PerformanceOverlay::UpdateShaderTestData(int shaderType, float frameTime, float costPerCall)
{
	UpdateShaderTestDataEntry(shaderType, frameTime, costPerCall);

	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;
	for (const auto& [type, data] : testData) {
		if (type >= 0)
			measuredSum += data.frameTime;
	}

	auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
	UpdateSummaryTestData(smoothedFrameTime, otherFrameTime, otherPercent, totalCostPerCall);

	testDataSource = TestDataSource::ManualShaderToggle;
	QueryPerformanceCounter(&testDataLastUpdated);
}

/**
  * @brief Updates test data for all shader types during A/B test Variant B execution
  *
  * This function captures comprehensive performance data for all shader types when
  * running in A/B test mode with Variant B (test config) active. It ensures that
  * all shader types, including Total and Other summary rows, have current test data
  * for accurate performance comparison.
  *
  * @note This function only captures data when A/B testing is enabled and using
  *       Variant B (test config). It does nothing in manual shader toggle mode.
  */
void PerformanceOverlay::UpdateAllShaderTestData()
{
	// Check if all shaders are disabled
	bool allDisabled = true;
	globals::state->ForEachShaderTypeWithIndex([&allDisabled]([[maybe_unused]] auto type, int classIndex) {
		if (globals::state->enabledClasses[classIndex]) {
			allDisabled = false;
		}
	});
	if (allDisabled) {
		testData.clear();
		testDataSource = TestDataSource::None;
		return;
	}

	// Only capture test data if we're in A/B test mode AND using Variant B (test config)
	auto* abTestingManager = ABTestingManager::GetSingleton();
	bool abTest = abTestingManager && abTestingManager->IsEnabled() && abTestingManager->IsUsingTestConfig();
	if (!abTest) {
		// If not in A/B test Variant B, don't capture test data
		return;
	}

	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;

	globals::state->ForEachShaderTypeWithMetrics([&measuredSum, this]([[maybe_unused]] auto type, int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, float percent, float costPerCall) {
		this->UpdateShaderTestDataEntry(typeIndex, frameTime, costPerCall, percent);
		measuredSum += frameTime;
	});

	auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
	UpdateSummaryTestData(smoothedFrameTime, otherFrameTime, otherPercent, totalCostPerCall);
	testDataSource = TestDataSource::ABTest_VariantB;
	QueryPerformanceCounter(&testDataLastUpdated);
}

std::string PerformanceOverlay::GetTestDataTooltip() const
{
	switch (testDataSource) {
	case TestDataSource::ABTest_VariantB:
		return std::string(T(TKEY("testdata_from_variant_b"), "Test data from Test (Variant B).\nLast updated: ")) + Util::TimeAgoStringQPC(testDataLastUpdated, state.overlayTimingFrequency) + T(TKEY("testdata_ago_suffix"), " ago.");
	case TestDataSource::ManualShaderToggle:
		return std::string(T(TKEY("testdata_from_manual_toggle"), "Test data from manual shader toggle.\nLast updated: ")) + Util::TimeAgoStringQPC(testDataLastUpdated, state.overlayTimingFrequency) + T(TKEY("testdata_ago_suffix"), " ago.");
	default:
		return T(TKEY("testdata_none"), "No test data available.");
	}
}

// --- TEST DATA CAPTURE LOGIC ---
// Test data is captured in two scenarios:
// 1. A/B Test Mode (Variant B): If abTestingEnabled && usingTestConfig, we continuously capture test data
//    for all shader types, "Other", and "Total" every frame. This allows live comparison between
//    Variant A (user config) and Variant B (test config).
// 2. Manual Shader Toggle: If any shader is disabled, we capture test data for the disabled shaders
//    (and summary rows) at the moment of disabling, and keep it until cleared. This allows users to
//    compare performance with/without specific shaders enabled.
// Test data is only cleared by the "Clear Test Data" button or if all shaders are disabled (rare edge case).
void PerformanceOverlay::CaptureTestData()
{
	auto* abTestingManager = ABTestingManager::GetSingleton();
	bool abTestActive = (abTestingManager && abTestingManager->IsEnabled() && abTestingManager->IsUsingTestConfig());
	bool anyShaderDisabled = false;
	globals::state->ForEachShaderTypeWithIndex([&anyShaderDisabled]([[maybe_unused]] auto type, int classIndex) {
		if (!globals::state->enabledClasses[classIndex]) {
			anyShaderDisabled = true;
		}
	});
	float smoothedFrameTime = static_cast<float>(this->state.smoothFrameTimeMs);
	float measuredSum = 0.0f;
	if (abTestActive) {
		measuredSum = 0.0f;
		globals::state->ForEachShaderTypeWithMetrics([&measuredSum, this]([[maybe_unused]] auto type, int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, float percent, float costPerCall) {
			this->UpdateShaderTestDataEntry(typeIndex, frameTime, costPerCall, percent);
			measuredSum += frameTime;
		});
		auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
		UpdateSummaryTestData(smoothedFrameTime, otherFrameTime, otherPercent, totalCostPerCall);
		testDataSource = TestDataSource::ABTest_VariantB;
		QueryPerformanceCounter(&testDataLastUpdated);
	} else if (anyShaderDisabled) {
		measuredSum = 0.0f;
		globals::state->ForEachShaderTypeWithMetrics([&measuredSum, this]([[maybe_unused]] auto type, int typeIndex, [[maybe_unused]] float drawCalls, float frameTime, float percent, float costPerCall) {
			bool enabled = globals::state->enabledClasses[typeIndex - 1];
			if (!enabled) {
				this->UpdateShaderTestDataEntry(typeIndex, frameTime, costPerCall, percent);
			}
			measuredSum += frameTime;
		});
		auto [otherFrameTime, otherPercent, totalCostPerCall] = CalculateSummaryData(smoothedFrameTime, measuredSum);
		UpdateSummaryTestData(smoothedFrameTime, otherFrameTime, otherPercent, totalCostPerCall);
		testDataSource = TestDataSource::ManualShaderToggle;
		QueryPerformanceCounter(&testDataLastUpdated);
	}
}

void PerformanceOverlay::ClearTestData()
{
	testData.clear();
	testDataSource = TestDataSource::None;
}

// Static helper method implementations
void PerformanceOverlay::UpdateShaderTestDataEntry(int shaderType, float frameTime, float costPerCall, float percent)
{
	testData[shaderType] = { frameTime, costPerCall, percent };
}

void PerformanceOverlay::UpdateSummaryTestData(float smoothedFrameTime, float otherFrameTime, float otherPercent, float totalCostPerCall)
{
	testData[magic_enum::enum_integer(SpecialShaderType::Other)] = { otherFrameTime, 0.0f, otherPercent };
	testData[magic_enum::enum_integer(SpecialShaderType::Total)] = { smoothedFrameTime, totalCostPerCall, 100.0f };
}
// ============================================================================
// PERFORMANCE OVERLAY STATE MANAGEMENT
// ============================================================================

void PerformanceOverlay::ResetFrameStats()
{
	state.smoothTimeSumMs = 0.0;
	state.smoothFrameWeight = 0.0;
	state.statsFrameTimes.clear();
	state.statsFrameTimeSumMs = 0.0;
	state.avgFps = 0.0f;
	state.onePercentLowFps = 0.0f;
	state.windowMinFrameTimeMs = 0.0f;
	state.windowMaxFrameTimeMs = 0.0f;
}

void PerformanceOverlay::AccumulateFrameStats()
{
	// The overlay only updates while drawn; a gap means the measured delta spans hidden frames
	const uint32_t frame = globals::state->frameCount;
	const bool contiguous = frame == state.lastStatsFrame + 1;
	const bool repeat = frame == state.lastStatsFrame;
	state.lastStatsFrame = frame;
	if (repeat)
		return;
	if (!contiguous) {
		ResetFrameStats();
		return;
	}
	if (state.frameTimeMs <= 0.0f)
		return;

	// Older frames fade by the time that has passed, not by how many frames came after, so the smoothing feels the
	// same at any frame rate; the ratio of the two sums stays frames / elapsed time
	const double timeConstantMs = std::max(settings.UpdateInterval, Settings::kMinSmoothingSeconds) * 1000.0;
	const double decay = std::exp(-state.frameTimeMs / timeConstantMs);
	state.smoothTimeSumMs = state.smoothTimeSumMs * decay + state.frameTimeMs;
	state.smoothFrameWeight = state.smoothFrameWeight * decay + 1.0;

	// Every frame counts, hitches included, so the average matches frames / elapsed time
	state.statsFrameTimes.push_back(state.frameTimeMs);
	state.statsFrameTimeSumMs += state.frameTimeMs;
	constexpr double windowMs = Settings::kStatsWindowSeconds * 1000.0;
	while (state.statsFrameTimes.size() > 1 && state.statsFrameTimeSumMs - state.statsFrameTimes.front() >= windowMs) {
		state.statsFrameTimeSumMs -= state.statsFrameTimes.front();
		state.statsFrameTimes.pop_front();
	}
}

void PerformanceOverlay::UpdateFrameStats()
{
	if (state.statsFrameTimes.empty() || state.statsFrameTimeSumMs < Settings::kStatsMinSeconds * 1000.0) {
		state.avgFps = 0.0f;
		state.onePercentLowFps = 0.0f;
		state.windowMinFrameTimeMs = 0.0f;
		state.windowMaxFrameTimeMs = 0.0f;
		return;
	}

	const auto [minIt, maxIt] = std::ranges::minmax_element(state.statsFrameTimes);
	state.windowMinFrameTimeMs = *minIt;
	state.windowMaxFrameTimeMs = *maxIt;

	state.avgFps = Util::CalcFPS(static_cast<float>(state.statsFrameTimeSumMs / state.statsFrameTimes.size()));

	// 1% low as the FPS of the 99th percentile frame time (CapFrameX "P1")
	std::vector<float> sorted(state.statsFrameTimes.begin(), state.statsFrameTimes.end());
	const size_t idx = static_cast<size_t>(0.99 * static_cast<double>(sorted.size() - 1));
	std::nth_element(sorted.begin(), sorted.begin() + idx, sorted.end());
	state.onePercentLowFps = Util::CalcFPS(sorted[idx]);
}

void PerformanceOverlay::UpdateGraphValues()
{
	// Check if Frame Generation is active
	const bool wasFrameGenerationActive = state.isFrameGenerationActive;
	state.isFrameGenerationActive = globals::features::upscaling.IsFrameGenerationActive();
	// A frame gap means the overlay was hidden, so frame generation may have restarted unseen
	const uint32_t frame = globals::state->frameCount;
	const bool sawPreviousFrame = frame == state.lastGraphFrame || frame == state.lastGraphFrame + 1;
	state.lastGraphFrame = frame;
	// Each frame generation session starts its post-FG graph empty rather than with an earlier session's frames
	if (state.isFrameGenerationActive && (!wasFrameGenerationActive || !sawPreviousFrame))
		state.postFGFrameTimeHistory.Clear();

	// Sync frame history buffer size with user settings
	settings.FrameHistorySize = std::clamp(
		settings.FrameHistorySize,
		settings.kMinFrameHistorySize,
		settings.kMaxFrameHistorySize);
	state.frameTimeHistory.Resize(settings.FrameHistorySize);
	state.postFGFrameTimeHistory.Resize(settings.FrameHistorySize);

	// The overlay draws during startup shader compilation, before DataLoaded runs.
	// The first update only takes the baseline: an interval measured from a counter
	// read moments earlier is not a frame, and would inflate FPS, the smoothed stats
	// and the graph. The draw shows the zero-initialised state until the next update.
	// The stats and graph frame markers still advance, so the next update counts as
	// contiguous rather than as a gap that would discard its interval.
	if (state.frequency == 0) {
		REX::W32::QueryPerformanceFrequency(&state.frequency);
		REX::W32::QueryPerformanceCounter(&state.lastFrameCounter);
		QueryPerformanceFrequency(&state.overlayTimingFrequency);
		QueryPerformanceCounter(&state.lastUpdateTime);
		state.lastStatsFrame = globals::state->frameCount;
		state.graphSampleGate.ShouldSample();
		return;
	}

	// Calculate counter deltas
	REX::W32::QueryPerformanceCounter(&state.currentFrameCounter);
	int64_t elapsedCounter = state.currentFrameCounter - state.lastFrameCounter;
	state.lastFrameCounter = state.currentFrameCounter;

	// Calculate frametime and fps
	state.frameTimeMs = Util::CalcFrameTime(elapsedCounter, state.frequency);
	state.fps = Util::CalcFPS(state.frameTimeMs);

	AccumulateFrameStats();

	// Calculate smooth values for display using the user-defined update interval
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	float deltaTime = (now.QuadPart - state.lastUpdateTime.QuadPart) /
	                  static_cast<float>(state.overlayTimingFrequency.QuadPart);
	state.lastUpdateTime = now;

	const bool sampleGraph = state.graphSampleGate.ShouldSample();

	if (sampleGraph) {
		const float oldFrameTime = state.frameTimeHistory.GetData()[state.frameTimeHistory.GetHeadIdx()];
		state.frameTimeHistory.Push(state.frameTimeMs);

		// Maintain instantaneous min/max tracking
		if (state.frameTimeMs > state.maxFrameTime) {
			state.maxFrameTime = state.frameTimeMs;
		} else if (state.frameTimeMs < state.minFrameTime) {
			state.minFrameTime = state.frameTimeMs;
		} else if (oldFrameTime == state.minFrameTime) {
			state.minFrameTime = *std::ranges::min_element(state.frameTimeHistory.GetData());
		} else if (oldFrameTime == state.maxFrameTime) {
			state.maxFrameTime = *std::ranges::max_element(state.frameTimeHistory.GetData());
		}
	}

	float avgFrameTime = kDefaultFrameTimeMs,
		  stdDev = 0.0f,
		  graphMin = 0.0f,
		  graphMax = Settings::kGraphSpreadMultiplier * kDefaultFrameTimeMs;
	// Calculate mean and standard deviation for normalized graph range
	if (!state.frameTimeHistory.GetData().empty()) {
		// Calculate average frame time
		avgFrameTime = std::accumulate(state.frameTimeHistory.GetData().begin(), state.frameTimeHistory.GetData().end(), 0.0f) / state.frameTimeHistory.GetData().size();

		// Calculate standard deviation
		float variance = 0.0f;
		for (float ft : state.frameTimeHistory.GetData()) {
			float diff = ft - avgFrameTime;
			variance += diff * diff;
		}
		variance /= state.frameTimeHistory.GetData().size();
		stdDev = std::sqrt(variance);

		// Calculate graph range
		float spread = std::clamp(stdDev * Settings::kGraphSpreadMultiplier, Settings::kGraphMinSpread, Settings::kGraphMaxSpread);
		graphMin = std::max(0.0f, avgFrameTime - spread);
		graphMax = avgFrameTime + spread;
	}

	// Exponential smoothing for stable graph scaling
	state.smoothedMinFrameTime = state.smoothedMinFrameTime + Settings::kSmoothingFactor * (graphMin - state.smoothedMinFrameTime);
	state.smoothedMaxFrameTime = state.smoothedMaxFrameTime + Settings::kSmoothingFactor * (graphMax - state.smoothedMaxFrameTime);

	state.frameGenerationMultiplier = 1.0f;
	if (state.isFrameGenerationActive) {
		auto& upscaling = globals::features::upscaling;
		if (upscaling.UsesDLSSGFrameGen()) {
			// Host present timing mirrors pre-FG (the SL pacer inserts generated frames
			// after Present); the reported flip count is the only host-visible post-FG signal.
			const float framesPresented = static_cast<float>(std::max(1u, upscaling.streamlineDX12.lastDLSSGFramesPresented));
			state.frameGenerationMultiplier = framesPresented;
			state.postFGFrameTimeMs = state.frameTimeMs / framesPresented;
			state.postFGFps = state.fps * framesPresented;
		} else {
			const float multiplier = static_cast<float>(upscaling.GetFrameGenerationMultiplier());
			state.frameGenerationMultiplier = multiplier;
			state.postFGFrameTimeMs = state.frameTimeMs / multiplier;
			state.postFGFps = state.fps * multiplier;
		}

		// Update post-FG smooth values when timer elapses
		if (state.updateTimer <= 0.0f) {
			state.postFGSmoothFps = state.postFGFps;
			state.postFGSmoothFrameTimeMs = state.postFGFrameTimeMs;
		}

		// Update post-FG frametime history
		if (sampleGraph)
			state.postFGFrameTimeHistory.Push(state.postFGFrameTimeMs);
	}

	// The smoothed FPS updates every frame
	if (state.smoothFrameWeight > 0.0 && state.smoothTimeSumMs > 0.0) {
		state.smoothFrameTimeMs = static_cast<float>(state.smoothTimeSumMs / state.smoothFrameWeight);
		state.smoothFps = Util::CalcFPS(state.smoothFrameTimeMs);
	} else {
		state.smoothFps = state.fps;
		state.smoothFrameTimeMs = state.frameTimeMs;
	}
	if (state.isFrameGenerationActive) {
		state.postFGSmoothFrameTimeMs = state.smoothFrameTimeMs / state.frameGenerationMultiplier;
		state.postFGSmoothFps = Util::CalcFPS(state.postFGSmoothFrameTimeMs);
	}

	// Avg and 1% low sort the whole window, so they refresh on the interval instead
	state.updateTimer += deltaTime;
	if (state.updateTimer >= std::max(settings.UpdateInterval, Settings::kMinStatsRefreshSeconds)) {
		UpdateFrameStats();
		state.updateTimer = 0.0f;
	}
}
namespace
{
	constexpr uint32_t kMaxABTestIntervalSeconds = 10;

	json CompositorSummaryJson(const CompositorVariantSummary& summary)
	{
		return { { "frames", summary.frames },
			{ "droppedFrames", summary.droppedFrames },
			{ "reprojectedFrames", summary.reprojectedFrames },
			{ "meanApplicationGpuMs", summary.meanApplicationGpuMs },
			{ "meanTotalRenderGpuMs", summary.meanTotalRenderGpuMs },
			{ "meanCompositorRenderGpuMs", summary.meanCompositorRenderGpuMs },
			{ "meanCompositorRenderCpuMs", summary.meanCompositorRenderCpuMs },
			{ "meanClientFrameIntervalMs", summary.meanClientFrameIntervalMs } };
	}

	/** @brief Run pacing from devbench args; absent keys keep the current pacing, and together applies to the one command only. */
	ABRunOptions RunOptionsFromArgs(const json& args, ABRunOptions options)
	{
		options.intervalSeconds = args.value("intervalSeconds", options.intervalSeconds);
		options.repeats = args.value("repeats", options.repeats);
		options.settleFrames = args.value("settleFrames", options.settleFrames);
		options.closeMenu = args.value("closeMenu", options.closeMenu);
		options.together = args.value("together", false);
		return options;
	}

	json ABTestStatus(const Feature*, const json&)
	{
		auto* manager = ABTestingManager::GetSingleton();
		const auto& aggregator = manager->GetAggregator();

		json drawCalls = json::array();
		for (const auto& row : aggregator.GetAggregatedResults()) {
			drawCalls.push_back({ { "label", row.label },
				{ "shaderType", row.shaderType },
				{ "meanAMs", row.meanA },
				{ "meanBMs", row.meanB },
				{ "deltaMs", row.delta },
				{ "medianAMs", row.medianA },
				{ "medianBMs", row.medianB },
				{ "framesA", row.frameCountA },
				{ "framesB", row.frameCountB } });
		}

		json settingsDiff = json::array();
		for (const auto& entry : manager->GetConfigDiffEntries()) {
			settingsDiff.push_back({ { "path", ABTestingManager::GetSettingsPathDisplayName(entry.path) },
				{ "a", entry.aValue },
				{ "b", entry.bValue } });
		}

		json status{ { "enabled", manager->IsEnabled() },
			{ "intervalSeconds", manager->GetTestInterval() },
			{ "usingTestConfig", manager->IsUsingTestConfig() },
			{ "warmingUp", aggregator.IsWarmingUp() },
			{ "durationSeconds", aggregator.GetTotalTestDuration() },
			{ "frames", aggregator.GetTotalFrameCount() },
			{ "intervals", aggregator.GetIntervals().size() },
			{ "drawCalls", std::move(drawCalls) },
			{ "settingsDiff", std::move(settingsDiff) } };

		status.update(manager->StatusJson());

		if (globals::game::isVR) {
			const auto& stats = manager->GetCompositorStats();
			status["compositor"] = { { "available", manager->IsCompositorTimingAvailable() },
				{ "rejectedFrames", stats.RejectedFrames() },
				{ "A", CompositorSummaryJson(stats.Summarize(ABVariant::A)) },
				{ "B", CompositorSummaryJson(stats.Summarize(ABVariant::B)) },
				{ "deltaApplicationGpuMs", stats.DeltaApplicationGpuMs() },
				{ "deltaTotalRenderGpuMs", stats.DeltaTotalRenderGpuMs() } };
		}
		return status;
	}
}

/** @brief Registers the video memory report and A/B test start, stop and status for devbench. */
void PerformanceOverlay::RegisterUxActions()
{
	FEATURE_QUERY("videoMemory", "Return who holds the tracked D3D11 video memory in MiB: every owner (label as in the menu), the largest allocations with the code that made them, usage according to Windows, and game targets left over from an earlier setup. enabled is false while Track VRAM was off at boot. Params: none.", [](const Feature* a_self, const json&) -> json {
		return static_cast<const PerformanceOverlay*>(a_self)->GetVideoMemoryReport();
	});

	FEATURE_COMMAND("startABTest",
		"Start the live in-game comparison, the same as the Start live comparison button in Performance > Benchmark > Live comparison. Variant B (TEST) is the settings active right now (set them first with openshaders.feature set, unsaved); variant A (USER) is the saved settings. It refuses when nothing has changed since the last save, because there would be nothing to compare. Variants swap every intervalSeconds (1-10, default 3); the first B interval is an unmeasured warm-up. Calling it while a comparison runs only changes the interval. Params: intervalSeconds (integer). Read results with the abTestStatus query; stop with stopABTest.",
		[](Feature*, const json& args) {
			const auto interval = args.value("intervalSeconds", 3u);
			if (interval < 1 || interval > kMaxABTestIntervalSeconds)
				throw std::runtime_error("intervalSeconds must be 1-10");
			auto* manager = ABTestingManager::GetSingleton();
			if (manager->IsComparisonRunning())
				throw std::runtime_error("A comparison is running; stop it with stopABTest first.");
			manager->SetTestInterval(interval);
			if (!manager->Enable())
				throw std::runtime_error(manager->LiveNotice());
		});

	FEATURE_COMMAND("stopABTest",
		"Stop the live comparison and restore the variant B (TEST) settings, the same as the Stop live comparison button in Performance > Benchmark > Live comparison; during a startSettingComparison or startPresetComparison run it cancels the run and restores the original settings. The live comparison's verdict is added to the runs in abTestStatus. Results stay readable through abTestStatus until the next start. Params: none.",
		[](Feature*, const json&) {
			ABTestingManager::GetSingleton()->Disable();
		});

	FEATURE_COMMAND("startSettingComparison",
		"Add a comparison of the current settings with one catalogued setting changed to the benchmark queue and, unless queueOnly, run the queue. A run is an A/B run per queued item: variant A is the current settings, variant B has the change, they alternate for intervalSeconds each (default 4) with the first frames of every interval ignored, and B intervals are bracketed by A so drift becomes uncertainty. The run closes the menu, ends by restoring the settings, reopens the menu and shows the result in the Performance overlay. The right-click 'Add to benchmark' on a setting queues the same comparison. With together true every queued change is applied at once and measured as one bundle, so the run reports their combined cost and not which one is responsible. Params: shortName (feature short name), key (the setting's serialized key), path (its serialized path, empty for a top-level key), value (the value to measure, in the shape the setting is saved in), queueOnly (boolean, default false), intervalSeconds, repeats (B intervals per item, default 2), settleFrames (default 45), closeMenu (default true), together (boolean, default false). Read progress and results with abTestStatus (queue, comparison, runs[]); stop with stopABTest.",
		[](Feature*, const json& args) {
			auto* manager = ABTestingManager::GetSingleton();
			if (manager->IsComparisonRunning())
				throw std::runtime_error("A comparison is running; stop it with stopABTest first.");
			manager->RunOptions() = RunOptionsFromArgs(args, manager->RunOptions());
			std::string error;
			if (!manager->QueueSettingByKey(args.value("shortName", std::string{}), args.value("key", std::string{}),
					args.value("path", std::string{}), args.value("value", json{}), &error) ||
				(!args.value("queueOnly", false) && !manager->RunQueue(&error)))
				throw std::runtime_error(error);
		});

	FEATURE_COMMAND("startPresetComparison",
		"Add a comparison with each Performance, Balanced and Quality preset (the Performance page presets) to the benchmark queue and, unless queueOnly, run the queue. A preset already in effect is reported as changing nothing, and one that changes a setting waiting for a restart (such as the upscaler quality mode) is reported as needing a restart and is not measured. The run closes the menu, ends by restoring the settings, reopens the menu and shows the results in the Performance overlay. together is refused here, because a preset replaces the settings it covers and cannot be combined with other changes. Params: shortName (limit the preset to one feature, omit for the global presets), queueOnly (boolean, default false), intervalSeconds (default 4), repeats (B intervals per item, default 2), settleFrames (default 45), closeMenu (default true), together (boolean, default false). Read progress and results with abTestStatus (queue, comparison, runs[]); stop with stopABTest.",
		[](Feature*, const json& args) {
			auto* manager = ABTestingManager::GetSingleton();
			if (manager->IsComparisonRunning())
				throw std::runtime_error("A comparison is running; stop it with stopABTest first.");
			manager->RunOptions() = RunOptionsFromArgs(args, manager->RunOptions());
			std::string error;
			if (!manager->QueueProfiles(args.value("shortName", std::string{}), &error) ||
				(!args.value("queueOnly", false) && !manager->RunQueue(&error)))
				throw std::runtime_error(error);
		});

	FEATURE_COMMAND("runComparisonQueue",
		"Run every queued comparison in order (what the Run benchmark button does) and empty the queue. Params: intervalSeconds, repeats, settleFrames, closeMenu as for startPresetComparison, and together (boolean, default false: apply every queued change at once and measure the bundle, which needs at least two queued changes and no preset). Read results with abTestStatus.",
		[](Feature*, const json& args) {
			auto* manager = ABTestingManager::GetSingleton();
			if (manager->IsComparisonRunning())
				throw std::runtime_error("A comparison is running; stop it with stopABTest first.");
			manager->RunOptions() = RunOptionsFromArgs(args, manager->RunOptions());
			std::string error;
			if (!manager->RunQueue(&error))
				throw std::runtime_error(error);
		});

	FEATURE_COMMAND("repeatComparisonRun",
		"Run the last benchmark again with the same changes and options (what the Repeat benchmark button does); the new results replace the old ones and the queue is left alone. Params: none.",
		[](Feature*, const json&) {
			auto* manager = ABTestingManager::GetSingleton();
			if (manager->IsComparisonRunning())
				throw std::runtime_error("A comparison is running; stop it with stopABTest first.");
			std::string error;
			if (!manager->RepeatRun(&error))
				throw std::runtime_error(error);
		});

	FEATURE_COMMAND("clearComparisonQueue",
		"Empty the benchmark queue without running it. Params: none.",
		[](Feature*, const json&) { ABTestingManager::GetSingleton()->ClearQueue(); });

	FEATURE_QUERY("abTestStatus",
		"Live comparison and benchmark state and results: enabled, comparisonRunning, queue (labels waiting for the next run), queueNotice (presets not added to the queue and why, such as needing a restart), liveNotice (why a live comparison start was refused), comparison (the label running now), comparisonIndex, comparisonCount, frameBudgetMs, runs[] (label, valid, meanAMs, meanBMs, deltaMs, uncertaintyMs against the bracketing A intervals, frameMeanAMs, frameMeanBMs, frameDeltaMs, frameUncertaintyMs over wall-clock frame time, fpsA and fpsB derived from it (0 when the frame series has no usable samples), percentOfBudget, headroomOnly (the frame time held and only the GPU cost moved, so the verdict is GPU headroom), verdict faster/slower/noChange, note) from startSettingComparison and startPresetComparison; intervalSeconds, usingTestConfig, warmingUp, durationSeconds, frames, intervals; drawCalls[] with mean and median frame time in ms for A and B and the B-minus-A delta (the per-shader-type rows read 0 in VR; the OS Passes row carries the GPU time there); settingsDiff[] (path, a, b); and in VR a compositor object with SteamVR frame timing per variant (mean application GPU = pre-submit plus post-submit scene time, total render GPU which also includes compositor work, compositor GPU and CPU, client frame interval, dropped frames, and frames the compositor reprojected for a CPU or GPU reason) plus deltaApplicationGpuMs and deltaTotalRenderGpuMs. compositor.available is false when the runtime returns no frame timing. Params: none.",
		ABTestStatus);
}
#undef I18N_KEY_PREFIX
