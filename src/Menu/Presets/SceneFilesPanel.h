#pragma once

#include "CSEditor/SceneManager/SceneSettingsManager.h"

#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>

struct ImGuiStorage;

namespace SceneFilesPanel
{
	/** @brief Selects one installed preset in the contents browser. */
	void OpenForPack(const std::string& id);
	/** @brief Draws preset files, value editing, selective copying and deletion. */
	void Draw();
	/** @brief Which saved scene values an export takes. */
	enum class ExportScope
	{
		User,         ///< The user's own entries
		Preset,       ///< Enabled presets' entries
		BaseSettings  ///< The user's own entries that a Base Settings pack may carry
	};
	/** @brief Draws the exporter's optional individual scene-setting selection. */
	void DrawExportSelection(std::optional<std::set<std::string>>& selected, ExportScope source,
		std::string_view search, std::optional<bool> selectAll, float listHeight, ImGuiStorage& rowState);
	struct ExportFileCounts
	{
		size_t selected;
		size_t total;
	};
	/** @brief Counts included scene files independently of the search filter. */
	ExportFileCounts GetExportFileCounts(const std::optional<std::set<std::string>>& selected, ExportScope source);
	/** @brief Returns the export keys for scene values in the given feature or tab. */
	std::set<std::string> GetExportSelection(const SceneSettingsManager::EntryLayerScope& scope, ExportScope source);
	/** @brief Whether the current source has selected scene values to export. */
	bool HasExportSelection(const std::optional<std::set<std::string>>& selected, ExportScope source);
	/** @brief Draws the value editor and pending confirmations once per overlay frame. */
	void DrawConfirmation();
	/** @brief Whether a pending confirmation owns input. */
	bool IsOpen();
	/** @brief Cancels pending edits and confirmations without changing files. */
	void Dismiss();
}
