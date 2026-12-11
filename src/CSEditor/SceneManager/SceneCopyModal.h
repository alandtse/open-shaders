#pragma once

#include "SceneSettingsManager.h"

/// The Copy dialog a Scene Manager page opens: pick the other side, see what lands, commit.
namespace SceneCopyModal
{
	/** @brief Opens the modal for a page, optionally limiting outgoing settings to one feature. */
	void Open(const SceneSettingsManager::SceneContextId& page, std::string_view featureShortName = {}, SceneSettingsManager::SettingSelection selection = std::nullopt);

	/** @brief Draws the modal if this page opened it. Call from the page's toolbar every frame. */
	void Draw(const SceneSettingsManager::SceneContextId& page, std::string_view featureShortName = {});

	/** @brief Starts a copy session hosted by the universal Manage Settings dialog. */
	void PrepareEmbedded();
	/** @brief Draws standalone source selection and destination review inside Manage Settings. */
	void DrawEmbedded();

	/** @brief Whether either source layer contains saved scene settings. */
	bool HasSources();
}
