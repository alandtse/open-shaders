#pragma once

#include <optional>
#include <string>
#include <vector>

/// Preset authoring dialog with upstream pack formats and export safeguards.
namespace PresetExportPanel
{
	/// Whether scene, form or base settings can be exported.
	bool CanExport();

	/// Opens the preset authoring dialog over the current page.
	void Open();
	/** @brief Opens CS Preset export with the feature or current tab's scene settings selected. */
	void OpenCS(const std::string& featureShortName, std::optional<std::vector<std::string>> pageKeys);
	/** @brief Draws preset contents, metadata, artwork and compatibility in the dialog. */
	void DrawPage();
	/** @brief Returns whether export or its confirmation still owns input. */
	bool IsOpen();
	/** @brief Cancels pending export and selection dialogs without writing files. */
	void Dismiss();

	/**
	 * @brief Opens the export dialog with Base Settings selected.
	 * @param featureShortName Feature owning the settings in pageKeys.
	 */
	void OpenBaseline(const std::string& featureShortName = {}, std::optional<std::vector<std::string>> pageKeys = std::nullopt);

	/// Draws confirmations and setting selectors once per overlay frame.
	void Draw();
}
