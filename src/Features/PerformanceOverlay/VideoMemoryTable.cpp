/**
 * @file VideoMemoryTable.cpp
 * @brief Who holds the D3D11 textures and buffers: the overlay's short table and the menu's full list.
 */

#include "Features/DX12/VideoMemoryBudget.h"
#include "Features/PerformanceOverlay.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ProfilingRenderer.h"
#include "Utils/Format.h"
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
	constexpr float kMinPageRows = 8.0f;
	constexpr double kMinShownShare = 0.01;  // Of the tracked total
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
	void DrawShareBar(const SectionTotals& a_totals, uint64_t a_tracked, float a_width)
	{
		constexpr float kHeightInFontSizes = 0.5f;
		const ImVec2 size(a_width, ImGui::GetFontSize() * kHeightInFontSizes);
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

	void TextRightAligned(const std::string& a_text)
	{
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(a_text.c_str()).x));
		ImGui::TextUnformatted(a_text.c_str());
	}

	void DrawSectionRow(Section a_section, uint64_t a_bytes, uint64_t a_tracked)
	{
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextColored(SectionColor(a_section), "%s", SectionLabel(a_section));
		ImGui::TableNextColumn();
		TextRightAligned(Util::FormatMegabytes(a_bytes));
		ImGui::TableNextColumn();
		TextRightAligned(std::format("{:.0f}%", 100.0 * static_cast<double>(a_bytes) / static_cast<double>(a_tracked)));
	}

	void DrawOwnerRow(const std::string& a_label, uint64_t a_bytes)
	{
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		const float indent = ImGui::GetFontSize();
		ImGui::Indent(indent);
		ImGui::TextUnformatted(a_label.c_str());
		ImGui::Unindent(indent);
		ImGui::TableNextColumn();
		TextRightAligned(Util::FormatMegabytes(a_bytes));
	}

	uint64_t QueryUsedBytes()
	{
		return globals::menu ? DX12Native::VideoMemoryBudget::QueryAdapter(globals::menu->GetDXGIAdapter3().get(), 0).localUsage : 0;
	}
}

void PerformanceOverlay::DrawVideoMemory(float width)
{
	const auto* ledger = Util::VideoMemoryTracker::GetLedger();
	if (!ledger)
		return;
	const auto summary = ledger->Summarize();
	if (summary.trackedBytes == 0)
		return;

	SectionTotals totals{};
	std::array<std::vector<const Util::VideoMemoryLedger::Row*>, static_cast<size_t>(Section::Count)> owners;
	for (const auto& row : summary.rows) {
		const auto index = static_cast<size_t>(SectionOf(row.group));
		totals[index] += row.bytes;
		owners[index].push_back(&row);
	}
	DrawShareBar(totals, summary.trackedBytes, width);

	if (!ImGui::BeginTable("##VideoMemory", 3, ImGuiTableFlags_SizingFixedFit, ImVec2(width, 0.0f)))
		return;
	ImGui::TableSetupColumn("##Owner", ImGuiTableColumnFlags_WidthStretch);
	ImGui::TableSetupColumn("##Size");
	ImGui::TableSetupColumn("##Share");

	const auto minShownBytes = static_cast<uint64_t>(static_cast<double>(summary.trackedBytes) * kMinShownShare);
	for (size_t index = 0; index < owners.size(); ++index) {
		const auto& rows = owners[index];
		if (rows.empty())
			continue;
		DrawSectionRow(static_cast<Section>(index), totals[index], summary.trackedBytes);

		uint64_t rest = totals[index];
		size_t shown = 0;
		// A single leftover owner is named: a summary row for it would take the same space.
		while (shown < rows.size() && ((shown < kMaxOwnersPerSection && rows[shown]->bytes >= minShownBytes) || shown + 1 == rows.size())) {
			DrawOwnerRow(OwnerLabel(*rows[shown]), rows[shown]->bytes);
			rest -= rows[shown++]->bytes;
		}
		if (shown < rows.size())
			DrawOwnerRow(I18n::GetSingleton()->Format(TKEY("video_memory_rest"), { { "count", std::to_string(rows.size() - shown) } }, "Smaller items ({count})"), rest);
	}
	ImGui::EndTable();
}

std::string PerformanceOverlay::GetVideoMemoryTotal()
{
	const auto* ledger = Util::VideoMemoryTracker::GetLedger();
	const uint64_t bytes = ledger ? ledger->TotalBytes() : 0;
	if (bytes == 0)
		return {};
	return I18n::GetSingleton()->Format(TKEY("video_memory_allocated"), { { "size", std::format("{:.2f} GB", static_cast<double>(bytes) / (kMiB * 1024.0)) } }, "{size} allocated");
}

void PerformanceOverlay::DrawVideoMemoryPage()
{
	const auto* ledger = Util::VideoMemoryTracker::GetLedger();
	if (!ledger) {
		ImGui::BeginDisabled(!loaded);
		DrawTrackVideoMemoryToggle();
		ImGui::EndDisabled();
		return;
	}

	struct OwnerRow
	{
		std::string name;
		Section section;
		uint64_t bytes;
	};
	enum Column
	{
		Name,
		Group,
		Size,
		Share
	};

	const auto summary = ledger->Summarize();
	static std::string search;
	Util::SearchField("##VideoMemorySearch", search, T("ui.search", "Search..."), ImGui::GetContentRegionAvail().x, true);

	std::vector<OwnerRow> rows;
	uint64_t shownBytes = 0;
	for (const auto& row : summary.rows) {
		OwnerRow owner{ OwnerLabel(row), SectionOf(row.group), row.bytes };
		if (!Util::StringMatchesSearch(owner.name, search) && !Util::StringMatchesSearch(SectionLabel(owner.section), search))
			continue;
		shownBytes += owner.bytes;
		rows.push_back(std::move(owner));
	}
	if (rows.empty()) {
		ImGui::TextDisabled("%s", T(TKEY("video_memory_no_match"), "Nothing matches."));
		return;
	}

	const auto byBytes = [](const OwnerRow& a_left, const OwnerRow& a_right, bool a_ascending) { return a_ascending ? a_left.bytes < a_right.bytes : a_left.bytes > a_right.bytes; };
	const size_t ownerCount = rows.size();
	Util::ShowSortedStringTableCustom<OwnerRow>(
		"##VideoMemoryOwners",
		{ T(TKEY("video_memory_owner"), "Used By"), T(TKEY("video_memory_group"), "Group"), T(TKEY("video_memory_size"), "Size"), T(TKEY("video_memory_share"), "Share") },
		rows, Size, false,
		{ [](const OwnerRow& a_left, const OwnerRow& a_right, bool a_ascending) { return Util::StringSortComparator(Util::ToLowerAscii(a_left.name), Util::ToLowerAscii(a_right.name), a_ascending); },
			[](const OwnerRow& a_left, const OwnerRow& a_right, bool a_ascending) { return Util::StringSortComparator(SectionLabel(a_left.section), SectionLabel(a_right.section), a_ascending); },
			byBytes, byBytes },
		[&](int, int a_column, const OwnerRow& a_row) {
			switch (a_column) {
			case Name:
				ImGui::TextUnformatted(a_row.name.c_str());
				break;
			case Group:
				if (a_row.section != Section::Count)
					ImGui::TextColored(SectionColor(a_row.section), "%s", SectionLabel(a_row.section));
				break;
			case Size:
				TextRightAligned(Util::FormatMegabytes(a_row.bytes));
				break;
			case Share:
				TextRightAligned(Util::FormatPercent(Util::CalculatePercentage(static_cast<float>(a_row.bytes), static_cast<float>(summary.trackedBytes))));
				break;
			}
		},
		{ { I18n::GetSingleton()->Format(TKEY("video_memory_total"), { { "count", std::to_string(ownerCount) } }, "Total ({count})"), Section::Count, shownBytes } },
		ImVec2(0.0f, std::max(ImGui::GetFrameHeightWithSpacing() * kMinPageRows, ImGui::GetContentRegionAvail().y)));
}

json PerformanceOverlay::GetVideoMemoryReport() const
{
	const auto* ledger = Util::VideoMemoryTracker::GetLedger();
	if (!ledger)
		return { { "enabled", false } };

	const auto toMiB = [](uint64_t a_bytes) { return static_cast<double>(a_bytes) / kMiB; };
	const auto summary = ledger->Summarize();
	const auto used = QueryUsedBytes();

	json rows = json::array();
	for (const auto& row : summary.rows)
		rows.push_back({ { "group", magic_enum::enum_name(row.group) }, { "owner", row.owner }, { "label", OwnerLabel(row) }, { "mib", toMiB(row.bytes) }, { "count", row.count } });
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
