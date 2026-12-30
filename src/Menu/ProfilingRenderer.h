#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <imgui.h>

#include "Profiler.h"
#include "Utils/Game.h"
#include "Utils/LegitProfiler.h"

/**
 * @brief Renders GPU and CPU profiling statistics, timing graphs, and per-feature timer breakdowns.
 *
 * Provides the Profiling page in the menu with frame time graphs, sortable
 * timing tables grouped by rendering pass, and per-feature timer views that
 * can be embedded in individual feature settings panels.
 */
class ProfilingRenderer
{
public:
	/** @brief Selects whether profiling displays GPU or CPU timing data. */
	enum class TimingMode
	{
		GPU,
		CPU
	};

	/**
	 * @brief Renders the main profiling statistics view with timing graph and pass table.
	 *
	 * Draws a frame time graph, a GPU/CPU mode toggle, and a grouped table of
	 * per-pass timing statistics with average, P95, and P99 columns.
	 *
	 * @param showTable If true, renders the detailed timing table below the graph.
	 * @param showModeToggle If true, renders the GPU/CPU timing mode toggle.
	 */
	static void RenderStatistics(bool showTable = true, bool showModeToggle = true);
	/** @brief Draws the current profiling graph without its legend or controls, respecting the profiling switch. */
	static void RenderCompactGraph(float height);

	/**
	 * @brief Draws a feature's cost chip at the cursor: its total average time and its video memory. The time
	 * opens a popover with the graph, the per-pass table and the overlay toggle. Draws nothing when the feature
	 * has neither or the chip would cross `rightLimit`.
	 *
	 * Call it every frame the feature page is shown: it also records the feature's graph, so the popover opens
	 * on a filled history.
	 *
	 * @param featurePrefix The feature's short name (e.g. "ScreenSpaceGI").
	 * @param rightLimit Screen x the chip must end before.
	 * @return True when the chip was drawn.
	 */
	static bool RenderFeatureCostChip(const std::string& featurePrefix, float rightLimit);

	/**
	 * @brief Width RenderFeatureCostChip would draw its chip at this frame, so a header can reserve room for it.
	 * @param featurePrefix The feature's short name.
	 * @return The chip width, or 0 when no chip would be drawn.
	 */
	static float MeasureFeatureCostChip(const std::string& featurePrefix);

	/**
	 * @brief Checks whether per-feature profiling can be shown.
	 *
	 * True when an executed GPU pass declared this feature prefix or a legacy
	 * profiler timer has produced a matching result.
	 *
	 * @param featurePrefix The feature's short name.
	 */
	static bool IsFeatureProfilingAvailable(const std::string& featurePrefix);

	/**
	 * @brief Renders the Performance Overlay's render-pass graph, leaving out the groups it hides.
	 *
	 * Uses its own graph history, so the Profiling page's unfiltered graph is unaffected.
	 */
	static void RenderOverlayGraph();

	/**
	 * @brief Gets the profiler groups (timer name prefixes before "::") reporting right now, in pass order.
	 */
	static std::vector<std::string> GetActiveGroups();

	/**
	 * @brief Gets the name to show for a profiler group: its feature's display name, or the group itself.
	 * @param group Profiler group, which for a feature is its short name.
	 */
	static std::string GetGroupDisplayName(const std::string& group);

	/**
	 * @brief Draws a checkbox that shows or hides a profiler group in the Performance Overlay's graph.
	 * Draws nothing while the Performance Overlay is not loaded.
	 * @param group Profiler group, which for a feature is its short name.
	 */
	static void RenderOverlayGroupToggle(const std::string& group);

	/**
	 * @brief Opens the Profiling page with a group expanded and scrolled into view.
	 * @param group Profiler group, which for a feature is its short name.
	 */
	static void OpenProfilingPage(const std::string& group);

private:
	static inline TimingMode timingMode = TimingMode::GPU;
	static inline float timeSinceLastUpdate = 0.0f;
	static inline float lastFrameTime = 0.0f;

	struct PassEntry
	{
		std::string label;
		float avgMs;
		float p95Ms;
		float p99Ms;
	};
	struct GroupEntry
	{
		std::string name;
		float totalAvgMs = 0.0f;
		float totalP95Ms = 0.0f;
		float totalP99Ms = 0.0f;
		std::vector<PassEntry> passes;
	};
	static inline float cachedTotalAvgMs = 0.0f;
	static inline float cachedMaxAvgMs = 0.0f;
	static inline float cachedMaxP95Ms = 0.0f;
	static inline float cachedMaxP99Ms = 0.0f;
	static inline std::vector<GroupEntry> cachedGroups;

	static inline ImGuiUtils::ProfilerGraph gpuGraph{ Profiler::kHistorySize };
	static inline Util::GraphSampleGate gpuGraphGate;

	static inline ImGuiUtils::ProfilerGraph overlayGraph{ Profiler::kHistorySize };
	static inline Util::GraphSampleGate overlayGraphGate;

	struct FeatureTimingEntry
	{
		std::string label;
		/// Feature-qualified name, so two features' same-named passes (e.g.
		/// both having a "Downsample") don't collide onto the same color.
		std::string colorKey;
		float timeMs;
		float avgMs;
		float p95Ms;
		float p99Ms;
	};
	struct FeatureTimingData
	{
		std::vector<FeatureTimingEntry> entries;
		float totalAvg = 0.0f;
		float totalP95 = 0.0f;
		float totalP99 = 0.0f;
		float maxAvg = 0.0f;
		float maxP95 = 0.0f;
		float maxP99 = 0.0f;
	};
	struct FeatureGraphState
	{
		ImGuiUtils::ProfilerGraph gpuGraph{ Profiler::kHistorySize };
		ImGuiUtils::ProfilerGraph cpuGraph{ Profiler::kHistorySize };
		Util::GraphSampleGate gpuGate;
		Util::GraphSampleGate cpuGate;
		FeatureTimingData data;
		int dataFrame = -1;
	};
	static inline std::unordered_map<std::string, FeatureGraphState> featureGraphs;

	/** @brief Group the Profiling page expands and scrolls to on its next draw; empty when none. */
	static inline std::string focusGroup;

	static ImU32 GetGroupColor(std::string_view groupName);
	static uint32_t ToLegitColor(ImU32 imColor);
	static ImVec4 HeatColor(float value, float maxValue);
	static void TextHeat(const char* fmt, float value, float maxValue);
	static void RenderTimingModeToggle();
	static void SetupTimingTableColumns(float passColumnWidth, bool includePercentColumn);
	static bool RenderGraph(float height, bool showLegend);
	static void UpdateStatistics(bool cpuMode);
	static std::string GetGroupName(std::string_view timerName);
	static bool IsFeatureTimerResult(const Profiler::TimerResult& result, std::string_view feature);

	static FeatureTimingData CollectFeatureTimingData(const std::string& featurePrefix, bool cpuMode);
	/** @brief The feature's timings in the current mode, collected at most once a frame; requests their capture. */
	static const FeatureTimingData& GetFeatureTimings(const std::string& featurePrefix);
	static int ComputeFeatureGraphLegendWidth(const FeatureTimingData& data, int totalWidth);
	/** @brief Records this frame's passes into the graph history, if the gate allows. */
	static void RecordFeatureTimingGraph(const FeatureTimingData& data, ImGuiUtils::ProfilerGraph& graph, Util::GraphSampleGate& gate);
	static void DrawFeatureTimingGraph(const FeatureTimingData& data, ImGuiUtils::ProfilerGraph& graph, float graphHeight);
	/** @brief Video memory the feature holds, or 0 when it holds under 1 MB or tracking is off. */
	static uint64_t GetFeatureVideoMemory(const std::string& featurePrefix);
	/** @brief The timings the cost chip shows, or null when there are none. */
	static const FeatureTimingData* FindShownFeatureTimings(const std::string& featurePrefix);
	/** @brief The cost chip's text: the total average time and the video memory, each when there is one. */
	static std::string FeatureCostChipLabel(const FeatureTimingData* data, uint64_t videoMemory);
	/** @brief One line with the video memory the feature holds, if any. */
	static void RenderFeatureVideoMemory(const std::string& featurePrefix);
	/** @brief The popover's body: mode toggle, graph, per-pass table, overlay toggle and the Profiling page link. */
	static void RenderFeatureTimersPopover(const std::string& featurePrefix, FeatureGraphState& state, const FeatureTimingData& data);
};
