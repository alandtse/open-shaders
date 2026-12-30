/**
 * @file VideoMemoryTable.cpp
 * @brief The performance overlay's video memory table: who holds the D3D11 textures and buffers.
 */

#include "Features/DX12/VideoMemoryBudget.h"
#include "Features/PerformanceOverlay.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ProfilingRenderer.h"
#include "Utils/UI.h"
#include "Utils/VideoMemoryTracker.h"

#include <array>
#include <format>
#include <imgui.h>

#define I18N_KEY_PREFIX "feature.perf_overlay."

namespace
{
	using Util::VideoMemoryGroup;

	constexpr double kMiB = static_cast<double>(DX12Native::VideoMemoryBudget::kMiB);
	constexpr size_t kMaxOwnersPerSection = 6;  // Keeps the whole table on a 1080p screen
	constexpr size_t kLargestReported = 40;

	enum class Section : size_t
	{
		Game,
		OpenShaders,
		Modules,
		Count
	};

	Section SectionOf(VideoMemoryGroup a_group)
	{
		switch (a_group) {
		case VideoMemoryGroup::OpenShaders:
			return Section::OpenShaders;
		case VideoMemoryGroup::Module:
			return Section::Modules;
		default:
			return Section::Game;
		}
	}

	const ImVec4& SectionColor(Section a_section)
	{
		static constexpr std::array<ImVec4, static_cast<size_t>(Section::Count)> kColors = {
			ImVec4(0.35f, 0.65f, 1.0f, 1.0f),
			ImVec4(1.0f, 0.62f, 0.12f, 1.0f),
			ImVec4(0.75f, 0.55f, 1.0f, 1.0f)
		};
		return kColors[static_cast<size_t>(a_section)];
	}

	const char* SectionLabel(Section a_section)
	{
		switch (a_section) {
		case Section::Game:
			return T(TKEY("video_memory_game"), "Game");
		case Section::OpenShaders:
			return Plugin::DISPLAY_NAME.data();
		default:
			return T(TKEY("video_memory_modules"), "Other mods and libraries");
		}
	}

	std::string OwnerLabel(const Util::VideoMemoryLedger::Row& a_row)
	{
		switch (a_row.group) {
		case VideoMemoryGroup::GameTextures:
			return T(TKEY("video_memory_game_textures"), "Textures");
		case VideoMemoryGroup::GameRenderTargets:
			return T(TKEY("video_memory_game_targets"), "Render targets");
		case VideoMemoryGroup::GameDepth:
			return T(TKEY("video_memory_game_depth"), "Depth and shadow maps");
		case VideoMemoryGroup::GameBuffers:
			return T(TKEY("video_memory_game_buffers"), "Buffers");
		default:
			return a_row.owner.empty() ? T(TKEY("video_memory_unnamed"), "Unnamed") : ProfilingRenderer::GetGroupDisplayName(a_row.owner);
		}
	}

	using SectionTotals = std::array<uint64_t, static_cast<size_t>(Section::Count)>;

	/** @brief One bar for the tracked total, split between the sections in their colors. */
	void DrawShareBar(const SectionTotals& a_totals, uint64_t a_tracked)
	{
		constexpr float kHeightInFontSizes = 0.5f;
		const ImVec2 size(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * kHeightInFontSizes);
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		ImGui::Dummy(size);
		uint64_t before = 0;
		for (size_t index = 0; index < a_totals.size(); ++index) {
			const auto edge = [&](uint64_t a_bytes) { return origin.x + size.x * static_cast<float>(static_cast<double>(a_bytes) / a_tracked); };
			const uint64_t after = before + a_totals[index];
			ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(edge(before), origin.y), ImVec2(edge(after), origin.y + size.y),
				ImGui::GetColorU32(SectionColor(static_cast<Section>(index))));
			before = after;
		}
	}

	void DrawRow(const std::string& a_label, uint64_t a_bytes, bool a_section, uint64_t a_tracked, const ImVec4* a_color = nullptr)
	{
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		const float indent = a_section ? 0.0f : ImGui::GetFontSize();
		if (indent > 0.0f)
			ImGui::Indent(indent);
		ImGui::TextColored(a_color ? *a_color : ImGui::GetStyleColorVec4(ImGuiCol_Text), "%s", a_label.c_str());
		if (indent > 0.0f)
			ImGui::Unindent(indent);
		ImGui::TableNextColumn();
		ImGui::Text("%.0f MB", static_cast<double>(a_bytes) / kMiB);
		ImGui::TableNextColumn();
		if (a_tracked > 0)
			ImGui::Text("%.0f%%", 100.0 * static_cast<double>(a_bytes) / static_cast<double>(a_tracked));
	}

	uint64_t QueryUsedBytes()
	{
		return globals::menu ? DX12Native::VideoMemoryBudget::QueryAdapter(globals::menu->GetDXGIAdapter3().get(), 0).localUsage : 0;
	}
}

void PerformanceOverlay::DrawVideoMemory()
{
	const auto* ledger = Util::VideoMemoryTracker::GetLedger();
	if (!ledger)
		return;
	const auto summary = ledger->Summarize();
	if (summary.trackedBytes == 0)
		return;

	SectionTotals totals{};
	for (const auto& row : summary.rows)
		totals[static_cast<size_t>(SectionOf(row.group))] += row.bytes;
	DrawShareBar(totals, summary.trackedBytes);

	if (!ImGui::BeginTable("##VideoMemory", 3, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX))
		return;
	ImGui::TableSetupColumn(T(TKEY("video_memory_owner"), "Used By"));
	ImGui::TableSetupColumn(T(TKEY("video_memory_size"), "Size"));
	ImGui::TableSetupColumn(T(TKEY("video_memory_share"), "Share"));
	ImGui::TableHeadersRow();

	DrawRow(T(TKEY("video_memory_tracked"), "Tracked total"), summary.trackedBytes, true, summary.trackedBytes);
	if (summary.leftoverBytes > 0)
		DrawRow(T(TKEY("video_memory_leftover"), "of which leftover game targets"), summary.leftoverBytes, false, summary.trackedBytes);
	if (const auto used = QueryUsedBytes())
		DrawRow(T(TKEY("video_memory_used"), "In use, reported by Windows"), used, true, 0);

	for (size_t index = 0; index < static_cast<size_t>(Section::Count); ++index) {
		const auto section = static_cast<Section>(index);
		uint64_t total = totals[index];
		if (total == 0)
			continue;
		DrawRow(SectionLabel(section), total, true, summary.trackedBytes, &SectionColor(section));

		size_t shown = 0;
		for (const auto& row : summary.rows) {
			if (SectionOf(row.group) != section)
				continue;
			if (shown++ == kMaxOwnersPerSection) {
				DrawRow(T(TKEY("video_memory_rest"), "Everything else"), total, false, summary.trackedBytes);
				break;
			}
			DrawRow(OwnerLabel(row), row.bytes, false, summary.trackedBytes);
			total -= row.bytes;
		}
	}
	ImGui::EndTable();
}

json PerformanceOverlay::GetVideoMemoryDiagnostics() const
{
	const auto* ledger = Util::VideoMemoryTracker::GetLedger();
	if (!ledger)
		return { { "enabled", false } };

	const auto toMiB = [](uint64_t a_bytes) { return static_cast<double>(a_bytes) / kMiB; };
	const auto summary = ledger->Summarize();
	const auto used = QueryUsedBytes();

	json rows = json::array();
	for (const auto& row : summary.rows)
		rows.push_back({ { "group", magic_enum::enum_name(row.group) }, { "owner", row.owner }, { "mib", toMiB(row.bytes) }, { "count", row.count } });
	json largest = json::array();
	for (const auto& allocation : ledger->Largest(kLargestReported))
		largest.push_back({ { "group", magic_enum::enum_name(allocation.group) }, { "owner", allocation.owner }, { "name", allocation.name }, { "origin", allocation.origin }, { "mib", toMiB(allocation.bytes) } });
	return {
		{ "enabled", true },
		{ "usedMiB", toMiB(used) },
		{ "trackedMiB", toMiB(summary.trackedBytes) },
		{ "leftoverTargetMiB", toMiB(summary.leftoverBytes) },
		{ "rows", std::move(rows) },
		{ "largest", std::move(largest) },
	};
}
