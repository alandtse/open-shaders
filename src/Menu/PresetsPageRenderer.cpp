#include "PresetsPageRenderer.h"
#include "PCH.h"

#include "BaselineManager.h"
#include "CSEditor/Browser/BrowserWidgets.h"
#include "CSEditor/EditorWindow.h"
#include "Feature.h"
#include "Fonts.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "Menu/IconLoader.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/Presets/ConflictPrompt.h"
#include "Menu/Presets/MissingSettings.h"
#include "Menu/Presets/PresetExportPanel.h"
#include "Menu/Presets/SceneFilesPanel.h"
#include "Menu/ThemeManager.h"
#include "Presets/PresetCompatibility.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "State.h"
#include "Util.h"
#include "Utils/Format.h"
#include "Utils/UI.h"
#include "Utils/UIAnim.h"

#include <algorithm>
#include <format>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

std::optional<UnifiedPresetCatalog::PresetType> PresetsPageRenderer::typeFilter;
std::string PresetsPageRenderer::searchBuffer;
std::string PresetsPageRenderer::selectedPackId;
bool PresetsPageRenderer::discovered = false;
float PresetsPageRenderer::stackedListRatio = ThemeManager::Constants::PRESET_STACKED_LIST_RATIO;
std::string PresetsPageRenderer::lightboxPackId;
int PresetsPageRenderer::lightboxImageIndex = -1;
bool PresetsPageRenderer::lightboxSuppressClose = false;

namespace
{
	enum class PresetPopup
	{
		None,
		Create,
		Manage
	};
	PresetPopup requestedPopup = PresetPopup::None;
	bool popupOpen = false;
	bool closePopup = false;
	constexpr const char* kCreatePopup = "###CreatePreset";
	constexpr const char* kManagePopup = "###ManagePresetSettings";
	bool g_showThemes = false;
	std::string g_selectedTheme;
	/** @brief How an image of another aspect ratio fills its box without stretching. */
	enum class ImageFit
	{
		Contain,  ///< Whole image shown, centred; the leftover box area is left empty
		Cover     ///< Box filled; the overflowing image edges are cropped
	};
	void DrawRoundedImage(ImDrawList* dl, ImTextureID texture, const ImVec2& p0, const ImVec2& p1, float rounding,
		ImageFit fit = ImageFit::Contain, ImU32 tint = ImGui::GetColorU32(IM_COL32_WHITE));

	ImVec4 ThemeAccent(const ThemeManager::ThemeInfo& info)
	{
		std::array<ImVec4, ImGuiCol_COUNT> palette{};
		Menu::PaletteFromJson(info.themeData.contains("Theme") ? info.themeData["Theme"] : info.themeData, palette);
		ImVec4 accent = palette[ImGuiCol_Header];
		accent.w = 1.0f;
		return accent;
	}

	/** @brief Draws the optional theme logo or a palette glyph in the theme accent. */
	void DrawThemeLogo(const ThemeManager::ThemeInfo& info, float size)
	{
		ImGui::Dummy(ImVec2(size, size));
		const auto& logo = Util::IconLoader::GetIcons().logoMonochrome;
		// The logo is stored large; the mip nearest the drawn size keeps small list icons from aliasing
		if (logo.texture)
			DrawRoundedImage(ImGui::GetWindowDrawList(), reinterpret_cast<ImTextureID>(Util::IconLoader::ViewForSize(logo.texture, ImVec2(size, size))),
				ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), 0.0f, ImageFit::Contain, ImGui::GetColorU32(ThemeAccent(info)));
		else
			Icons::DrawCenteredGlyph(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImVec2(size, size),
				size, Icons::TI(ICON_TI_PALETTE), ImGui::GetColorU32(ThemeAccent(info)));
	}

	void OpenThemesFolder()
	{
		// The game's Data path only exists inside a mod manager's virtual file system, which Explorer cannot see;
		// open the folder on disk that holds the plugin instead
		std::filesystem::path themesPath = Util::PathHelpers::GetThemesRealPath();
		std::error_code ec;
		if (Util::PathHelpers::GetRootRealPath().empty() || !std::filesystem::is_directory(themesPath, ec))
			themesPath = ThemeManager::GetSingleton()->GetThemesDirectory();
		ShellExecuteW(nullptr, L"open", themesPath.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	const char* BackendLabelE11(bool compact)
	{
		return compact ? "E11" : "Effects 11";
	}

	const char* BackendLabelCS(bool compact)
	{
		return compact ? "CS" : T("menu.presets.source_cs", "CS Presets");
	}

	const char* BackendLabelBaseline(bool)
	{
		return T("menu.presets.filter_baseline", "Base Settings");
	}

	float BadgeGap()
	{
		return ImGui::GetStyle().ItemInnerSpacing.x;
	}

	/** @brief Add a badge gap to width unless this is the first badge. */
	void AppendBadgeGap(float& width, bool& needGap)
	{
		if (needGap)
			width += BadgeGap();
		needGap = true;
	}

	/** @brief A preset type label with its informational text color. */
	struct BackendBadge
	{
		const char* label;
		ImVec4 color;
	};

	/** @brief Calls visit with a BackendBadge for each backend present, in display order. */
	template <typename Visitor>
	void ForEachBackendBadge(bool hasE11, bool hasCSPresets, bool hasBaseline, bool compact, Visitor&& visit)
	{
		const auto& palette = globals::menu->GetTheme().StatusPalette;
		if (hasE11)
			visit(BackendBadge{ BackendLabelE11(compact), palette.InfoColor });
		if (hasCSPresets)
			visit(BackendBadge{ BackendLabelCS(compact), palette.Warning });
		if (hasBaseline)
			visit(BackendBadge{ BackendLabelBaseline(compact), palette.SuccessColor });
	}

	bool CanApplyPack(const UnifiedPresetCatalog::PackInfo& pack)
	{
		return pack.valid && (pack.hasEffects11 || pack.hasCSPresets || pack.hasBaseline || pack.hasFormEdits);
	}

	void ReportPresetChangeFailure()
	{
		EditorWindow::GetSingleton()->ShowNotification(
			T("menu.presets.operation_failed", "Could not apply this preset change. Check the log for details."),
			Util::Colors::GetWarning());
	}

	void ApplyPack(const UnifiedPresetCatalog::PackInfo& pack)
	{
		if (UnifiedPresetCatalog::GetSingleton().ApplyPack(pack.id))
			logger::info("[Presets] Applied pack '{}'", pack.id);
		else
			ReportPresetChangeFailure();
	}

	/// Conflicting settings listed under a warning before the rest are only counted.
	constexpr size_t kMaxListedConflicts = 5;

	/** @brief Lists the settings two packs set differently, so an author can find them. */
	void DrawConflictingSettings(const std::string& packId, const std::string& otherId)
	{
		const auto& settings = UnifiedPresetCatalog::GetSingleton().GetConflictingSettings(packId, otherId);
		ImGui::Indent();
		for (const auto& setting : settings | std::views::take(kMaxListedConflicts))
			Util::Text::WrappedSecondary("%s", setting.c_str());
		if (settings.size() > kMaxListedConflicts)
			Util::Text::WrappedSecondary("%s", I18n::GetSingleton()->Format("menu.presets.conflict_more",
																	   { { "count", std::to_string(settings.size() - kMaxListedConflicts) } }, "and {count} more")
												   .c_str());
		ImGui::Unindent();
	}

	/** @brief Lists the enabled packs this one shares scene settings or forms with, by which of the two wins. */
	void DrawConflicts(const UnifiedPresetCatalog& catalog, const UnifiedPresetCatalog::PackInfo& pack)
	{
		const auto conflicts = catalog.GetConflictingPacks(pack.id);
		for (const bool wins : { true, false }) {
			bool headingDrawn = false;
			for (const auto& id : conflicts) {
				const auto* other = catalog.FindPack(id);
				if (!other || catalog.WinsOver(pack.id, id) != wins)
					continue;
				if (!std::exchange(headingDrawn, true))
					Util::Text::WrappedWarning("%s", !wins                               ? T("menu.presets.conflict_overridden", "Overridden by:") :
													 catalog.IsScenePackEnabled(pack.id) ? T("menu.presets.conflict_overrides", "Overrides:") :
																						   T("menu.presets.conflict_would_override", "When applied, overrides:"));
				ImGui::BulletText("%s", other->name.c_str());
				DrawConflictingSettings(pack.id, id);
			}
		}
	}

	Util::ConfirmationPopup applyConfirmation;
	Util::ConfirmationPopup deleteConfirmation;
	std::string pendingDeletePackId;
	bool deleteFailed = false;
	/// Pack awaiting applyConfirmation; looked up again on confirm since a rescan may replace it.
	std::string pendingApplyPackId;

	/** @brief Applies the pack, first asking for confirmation when its compatibility check found problems. */
	void RequestApplyPack(const UnifiedPresetCatalog::PackInfo& pack)
	{
		const auto replaced = UnifiedPresetCatalog::GetSingleton().GetReplacedPacks(pack.id);
		if (!pack.compat.HasIssues() && replaced.empty()) {
			ApplyPack(pack);
			return;
		}
		const auto prompt = PresetCompatibility::GetConflictPrompt(replaced.size());
		std::string message;
		for (const auto* line : { &pack.compat.versionMessage, &pack.compat.featuresMessage }) {
			if (!line->empty())
				message += (message.empty() ? "" : "\n\n") + *line;
		}

		if (!replaced.empty()) {
			if (!message.empty())
				message += "\n\n";
			message += prompt.message;
		}

		pendingApplyPackId = pack.id;
		applyConfirmation.title = T("menu.presets.compat_apply_title", "Compatibility warning");
		applyConfirmation.message = std::move(message);
		applyConfirmation.bulletItems.clear();
		for (const auto& id : replaced) {
			const auto* other = UnifiedPresetCatalog::GetSingleton().FindPack(id);
			applyConfirmation.bulletItems.push_back(other ? other->name : id);
		}
		applyConfirmation.confirmLabel = prompt.confirmLabel;
		applyConfirmation.cancelLabel = T("ui.cancel", "Cancel");
		applyConfirmation.Request();
	}

	constexpr float kDuplicateModalWidthEm = 24.0f;
	constexpr const char* kDuplicatePopupId = "###DuplicatePack";
	Util::DeferredModal duplicateModal;
	std::string duplicateSourceId;
	std::string duplicateName;
	/// set on success, picked up by Render to select the copy
	std::string duplicatedPackId;
	bool duplicateFailed = false;

	void RequestDuplicatePack(const UnifiedPresetCatalog::PackInfo& pack)
	{
		duplicateSourceId = pack.id;
		duplicateName = I18n::GetSingleton()->Format("menu.presets.duplicate_default_name", { { "name", pack.name } }, "{name} Copy");
		duplicateFailed = false;
		duplicateModal.Request();
	}

	void DrawDuplicateContents()
	{
		const auto& palette = globals::menu->GetTheme().StatusPalette;
		if (ImGui::IsWindowAppearing())
			ImGui::SetKeyboardFocusHere();
		ImGui::SetNextItemWidth(-FLT_MIN);
		const bool entered = ImGui::InputText("##DuplicateName", &duplicateName, ImGuiInputTextFlags_EnterReturnsTrue);
		if ((ImGui::IsItemActive() || ImGui::IsItemDeactivated()) && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			globals::menu->ConsumeEscape();

		const auto newId = Util::FileHelpers::SanitizeFileName(duplicateName);
		const bool hidden = Util::PathHelpers::IsHiddenLibraryEntry(std::string_view(newId));
		const bool taken = !newId.empty() && !Util::PathHelpers::GetUnifiedPackPaths(newId).empty();
		if (taken)
			ImGui::TextColored(palette.Error, "%s", T("menu.presets.duplicate_taken", "A preset with this name already exists."));
		else if (hidden)
			ImGui::TextColored(palette.Error, "%s", T("menu.presets.duplicate_hidden", "Names starting with '_' or '.' are hidden from the Presets browser."));
		else if (duplicateFailed)
			ImGui::TextColored(palette.Error, "%s", T("menu.presets.duplicate_failed", "The preset could not be copied. See the log."));

		const bool canDuplicate = !newId.empty() && !hidden && !taken;
		ImGui::BeginDisabled(!canDuplicate);
		const bool clicked = Util::Button(T("menu.presets.duplicate_confirm", "Duplicate"));
		ImGui::EndDisabled();
		if (canDuplicate && (clicked || entered)) {
			const auto newPackId = UnifiedPresetCatalog::GetSingleton().DuplicatePack(duplicateSourceId, duplicateName);
			duplicateFailed = newPackId.empty();
			if (!duplicateFailed) {
				duplicatedPackId = newPackId;
				ImGui::CloseCurrentPopup();
			}
		}
		ImGui::SameLine();
		if (Util::Button(T("ui.cancel", "Cancel")))
			ImGui::CloseCurrentPopup();
	}

	/** @brief Width over height of a 2D texture view, or 1 when it cannot be read. */
	float TextureAspect(ID3D11ShaderResourceView* view)
	{
		winrt::com_ptr<ID3D11Resource> resource;
		view->GetResource(resource.put());
		const auto texture = resource.try_as<ID3D11Texture2D>();
		if (!texture)
			return 1.0f;
		D3D11_TEXTURE2D_DESC desc;
		texture->GetDesc(&desc);
		return desc.Height ? static_cast<float>(desc.Width) / static_cast<float>(desc.Height) : 1.0f;
	}

	/** @brief Draws an image in a rounded box at its own aspect ratio, never stretched. */
	void DrawRoundedImage(ImDrawList* dl, ImTextureID texture, const ImVec2& p0, const ImVec2& p1, float rounding, ImageFit fit, ImU32 tint)
	{
		const float imageAspect = TextureAspect(reinterpret_cast<ID3D11ShaderResourceView*>(texture));
		const float boxW = p1.x - p0.x;
		const float boxH = p1.y - p0.y;
		const float boxAspect = boxW / boxH;
		const bool imageWiderThanBox = imageAspect > boxAspect;
		ImVec2 min = p0, max = p1, uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
		if (fit == ImageFit::Contain) {
			if (imageWiderThanBox) {
				const float inset = (boxH - boxW / imageAspect) * 0.5f;
				min.y += inset;
				max.y -= inset;
			} else {
				const float inset = (boxW - boxH * imageAspect) * 0.5f;
				min.x += inset;
				max.x -= inset;
			}
		} else if (imageWiderThanBox) {
			const float crop = (1.0f - boxAspect / imageAspect) * 0.5f;
			uv0.x = crop;
			uv1.x = 1.0f - crop;
		} else {
			const float crop = (1.0f - imageAspect / boxAspect) * 0.5f;
			uv0.y = crop;
			uv1.y = 1.0f - crop;
		}
		dl->AddImageRounded(texture, min, max, uv0, uv1, tint, rounding);
	}

	/** @brief Circular translucent arrow button centered on center; returns true when clicked. */
	bool DrawCarouselArrow(const char* id, Icons::GlyphRef icon, const ImVec2& center, float diameter)
	{
		ImGui::SetCursorScreenPos(ImVec2(center.x - diameter * 0.5f, center.y - diameter * 0.5f));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, diameter * 0.5f);
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
		ImGui::PushStyleColor(ImGuiCol_Button, ThemeManager::Constants::PRESET_VIEWER_ARROW_COLOR);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ThemeManager::Constants::PRESET_VIEWER_ARROW_HOVER_COLOR);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ThemeManager::Constants::PRESET_VIEWER_ARROW_ACTIVE_COLOR);

		// Rounded to a circle by the pushed FrameRounding
		const bool clicked = Util::Button(id, ImVec2(diameter, diameter));
		Icons::DrawCenteredGlyph(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectSize(), icon, ImGui::GetColorU32(ImGuiCol_Text));

		ImGui::PopStyleColor(3);
		ImGui::PopStyleVar(4);
		return clicked;
	}

	void DrawPackMetadata(const UnifiedPresetCatalog::PackInfo& pack, const std::string& metaLine)
	{
		const auto& missing = BaselineManager::GetSingleton()->GetMissingSettings(pack.id);
		if (!metaLine.empty()) {
			if (!missing.empty())
				ImGui::AlignTextToFramePadding();
			Util::Text::Secondary("%s", metaLine.c_str());
		}
		if (missing.empty())
			return;

		const auto* title = T("menu.presets.missing_settings", "Missing settings");
		ImGui::PushID(pack.id.c_str());
		const SKSE::stl::scope_exit restoreID([] { ImGui::PopID(); });
		PresetMissingSettings::DrawButton(!metaLine.empty(), Util::IconButtonSize(), [](const char* id) {
			return Util::IconButton(id, Icons::TI(ICON_TI_EXCLAMATION_CIRCLE), nullptr, false, ImGui::GetColorU32(Util::Colors::GetWarning()));
		});
		if (!ImGui::IsPopupOpen(PresetMissingSettings::kPopup)) {
			Util::AddTooltip(title);
			return;
		}
		PresetMissingSettings::DrawPopup(missing, title,
			T("menu.presets.missing_settings_note", "This version of {brand} skips these settings. The rest of the preset still applies."),
			[](const std::string& featureName) {
				auto* feature = Feature::FindRegisteredFeatureByShortName(featureName);
				return feature ? feature->GetDisplayName() : featureName;
			});
	}

	/** @brief Lists the preset's features and disable-at-boot choices. */
	void DrawBaselineDetails(const UnifiedPresetCatalog::PackInfo& pack)
	{
		ImGui::Spacing();
		if (!pack.baselineFeatures.empty()) {
			ImGui::SeparatorText(T("menu.presets.baseline_features", "Included features"));
			for (const auto& featureName : pack.baselineFeatures) {
				auto* feature = Feature::FindFeatureByShortName(featureName);
				if (feature)
					ImGui::BulletText("%s", feature->GetDisplayName().c_str());
				else
					ImGui::BulletText("%s %s", featureName.c_str(), T("menu.presets.baseline_feature_unavailable", "(not available)"));
			}
		}
		if (!pack.disableAtBoot.empty()) {
			ImGui::Spacing();
			ImGui::SeparatorText(T("menu.presets.baseline_boot", "Disable at boot"));
			Util::Text::WrappedDisabled("%s", T("menu.presets.baseline_boot_note",
												  "Saved choices take priority over presets. Restart the game after changing a boot setting."));
			std::vector<std::pair<std::string, bool>> bootEntries(pack.disableAtBoot.begin(), pack.disableAtBoot.end());
			std::ranges::sort(bootEntries, {}, &std::pair<std::string, bool>::first);
			const auto* bootBase = globals::state->GetFeatureBase("Disable at Boot");
			for (const auto& [featureName, disabled] : bootEntries) {
				auto* feature = Feature::FindFeatureByShortName(featureName);
				const auto label = feature ? feature->GetDisplayName() : featureName;
				ImGui::BulletText("%s: %s", label.c_str(),
					disabled ? T("menu.features.disabled", "Disabled") : T("menu.features.enabled", "Enabled"));
				if (!feature || feature->IsAlwaysEnabled() || !UnifiedPresetCatalog::GetSingleton().IsBaselineEnabled(pack.id) ||
					globals::state->IsFeatureDisabled(featureName) == disabled)
					continue;
				const bool winsAmongPresets = bootBase && bootBase->contains(featureName) && bootBase->at(featureName) == disabled;
				Util::Text::WrappedDisabled("%s", winsAmongPresets ?
													  T("menu.presets.baseline_boot_user_choice", "Your saved choice takes priority.") :
													  T("menu.presets.baseline_boot_other_preset", "Another enabled preset has higher priority."));
				if (winsAmongPresets) {
					ImGui::PushID(featureName.c_str());
					if (ImGui::SmallButton(T("menu.presets.baseline_boot_use_preset", "Use Preset Value")))
						globals::state->ResetFeatureBootPreference(featureName);
					ImGui::PopID();
				}
			}
		}
	}

	/// Floor for a list row's name width, in font sizes, so badges cannot squeeze it to nothing.
	constexpr float kMinRowNameFontSizes = 5.0f;
	/// Narrowest the detail title column may get, in font sizes, before the badges move beneath it.
	constexpr float kMinTitleColumnFontSizes = 14.0f;

	std::array<const char*, 5> PresetFilterLabels()
	{
		return { T("menu.presets.filter_all", "All"), T("menu.presets.filter_e11", "E11"), T("menu.presets.filter_cs", "CS"),
			T("menu.presets.filter_baseline", "Base Settings"), T("menu.presets.themes", "UI Themes") };
	}

	/** @brief Apply or disable the pack, duplicate it, open its folder, or request deletion. */
	void DrawPackActions(UnifiedPresetCatalog& catalog, const UnifiedPresetCatalog::PackInfo& pack)
	{
		const auto& theme = globals::menu->GetTheme();
		const bool packActive = catalog.IsScenePackEnabled(pack.id);
		const bool baselineEnabled = catalog.IsBaselineEnabled(pack.id);

		// Each button after the first wraps to a new row when the pane is too narrow to hold it.
		const bool enabled = packActive || baselineEnabled;
		ImGui::BeginDisabled(!enabled && !CanApplyPack(pack));
		{
			if (!enabled) {
				const ImVec4& info = theme.StatusPalette.InfoColor;
				const float lift = ThemeManager::Constants::PRESET_BUTTON_HOVER_LIFT;
				ImGui::PushStyleColor(ImGuiCol_Button, info);
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(std::min(1.0f, info.x + lift), std::min(1.0f, info.y + lift), std::min(1.0f, info.z + lift), 1.0f));
				ImGui::PushStyleColor(ImGuiCol_ButtonActive, info);
				ImGui::PushStyleColor(ImGuiCol_Text, ThemeManager::Constants::PRESET_APPLY_TEXT_COLOR);
			}
			const SKSE::stl::scope_exit restoreColors([&] {
				if (!enabled)
					ImGui::PopStyleColor(4);
			});
			if (Util::ButtonWithFlash(enabled ? T("menu.presets.disable", "Disable Presets") : T("menu.presets.apply", "Enable Preset"))) {
				if (enabled) {
					if (!catalog.DisablePack(pack.id))
						ReportPresetChangeFailure();
				} else
					RequestApplyPack(pack);
			}
		}
		ImGui::EndDisabled();

		if (pack.hasCSPresets || pack.hasBaseline || pack.hasFormEdits) {
			BrowserUI::SameLineIfFits(ImGui::CalcTextSize(T("menu.presets.manage_contents", "Manage Preset...")).x + ImGui::GetStyle().FramePadding.x * 2.0f);
			if (Util::Button(T("menu.presets.manage_contents", "Manage Preset...")))
				PresetsPageRenderer::OpenContents(pack.id);
		}

		const Icons::GlyphRef folderIcon = Icons::TI(ICON_TI_FOLDER_OPEN);
		BrowserUI::SameLineIfFits(Icons::CalcGlyphSize(folderIcon).x + ImGui::GetStyle().FramePadding.x * 2.0f);
		{
			auto _style = Util::TransparentIconButtonStyle();
			ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
			if (Util::LabeledButton("##OpenPack", folderIcon))
				catalog.OpenPackFolder(pack.id);
			ImGui::PopStyleVar();
		}
		Util::AddTooltip(T("menu.presets.open_pack", "Open Preset Folder"));

		if (pack.source == UnifiedPresetCatalog::SourceKind::UnifiedPack && pack.valid) {
			BrowserUI::SameLineIfFits(Util::IconButtonSize());
			if (Util::IconButton("##DuplicatePack", Icons::TI(ICON_TI_COPY), T("menu.presets.duplicate", "Duplicate Preset")))
				RequestDuplicatePack(pack);
		}

		if (catalog.CanDeletePack(pack.id)) {
			BrowserUI::SameLineIfFits(BrowserUI::IconButtonSize());
			if (BrowserUI::IconButton("##DeletePreset", Icons::TI(ICON_TI_TRASH), T("menu.presets.delete", "Delete Preset"), false, BrowserUI::DestructiveIconColor())) {
				deleteFailed = false;
				pendingDeletePackId = pack.id;
				deleteConfirmation.title = T("menu.presets.delete", "Delete Preset");
				deleteConfirmation.message = std::vformat((pack.source == UnifiedPresetCatalog::SourceKind::LegacyBaseline || pack.source == UnifiedPresetCatalog::SourceKind::LegacyScene) ?
															  T("menu.presets.delete_legacy_confirm", "Disable and remove {} from Presets? Original legacy files will be kept.") :
															  T("menu.presets.delete_confirm", "Disable and delete {}? Its folder will be moved to the library's hidden deleted-presets folder."),
					std::make_format_args(pack.name));
				deleteConfirmation.confirmLabel = T("menu.presets.delete", "Delete Preset");
				deleteConfirmation.cancelLabel = T("ui.cancel", "Cancel");
				deleteConfirmation.focus = Util::ConfirmationPopup::Focus::Cancel;
				deleteConfirmation.Request();
			}
		}
	}

	void DrawPackMessages(UnifiedPresetCatalog& catalog, const UnifiedPresetCatalog::PackInfo& pack)
	{
		if (deleteFailed)
			Util::Text::WrappedError("%s", T("menu.presets.delete_failed", "Could not delete this preset. Check the log for details."));
		if (!pack.valid && !pack.invalidReason.empty())
			Util::Text::WrappedError("%s", pack.invalidReason.c_str());
		PresetCompatibility::DrawWarnings(pack.compat, false);
		if (!catalog.IsScenePackEnabled(pack.id) && !catalog.IsBaselineEnabled(pack.id)) {
			const auto replaced = catalog.GetReplacedPacks(pack.id);
			if (!replaced.empty()) {
				Util::Text::WrappedWarning("%s", T("menu.presets.conflict_disabled", "Enabling this preset will disable:"));
				for (const auto& id : replaced)
					if (const auto* other = catalog.FindPack(id))
						ImGui::BulletText("%s", other->name.c_str());
			}
		}
		DrawConflicts(catalog, pack);
	}

	std::optional<bool> DrawPriorityActions(const ImVec2& origin, float height, bool canRaise, bool canLower)
	{
		const std::string explanation = std::string("\n") + T("menu.presets.load_order_tooltip",
																"A preset wins any setting or form edit it shares with the presets below it. A location or weather setting still wins over a broader one, whichever preset it is from, and your own edits win over all of them.");
		std::optional<bool> raise;
		{
			const Util::DisableGuard unavailable(!canRaise);
			ImGui::SetCursorScreenPos(origin);
			if (Util::IconButton("##Raise", Icons::TI(ICON_TI_CHEVRON_UP), (T("menu.presets.move_up", "Raise priority") + explanation).c_str()))
				raise = true;
		}
		{
			const Util::DisableGuard unavailable(!canLower);
			ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height - Util::IconButtonSize()));
			if (Util::IconButton("##Lower", Icons::TI(ICON_TI_CHEVRON_DOWN), (T("menu.presets.move_down", "Lower priority") + explanation).c_str()))
				raise = false;
		}
		return raise;
	}
}

float PresetsPageRenderer::MeasureBackendBadgesWidth(bool hasE11, bool hasCSPresets, bool hasBaseline, bool compact)
{
	float width = 0.0f;
	bool needGap = false;
	ForEachBackendBadge(hasE11, hasCSPresets, hasBaseline, compact, [&](const BackendBadge& badge) {
		AppendBadgeGap(width, needGap);
		width += Util::MeasureBadgeWidth(badge.label);
	});
	return width;
}

void PresetsPageRenderer::DrawBackendBadges(bool hasE11, bool hasCSPresets, bool hasBaseline, bool compact, bool muted)
{
	const float gap = BadgeGap();

	ImGui::BeginGroup();
	bool needGap = false;
	ForEachBackendBadge(hasE11, hasCSPresets, hasBaseline, compact, [&](const BackendBadge& badge) {
		if (needGap)
			ImGui::SameLine(0.0f, gap);
		needGap = true;
		Util::Badge(badge.label, muted ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) : badge.color);
	});
	ImGui::EndGroup();
}

void PresetsPageRenderer::RenderToolbar()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto& style = ImGui::GetStyle();
	const char* createLabel = T("menu.presets.create", "Create Preset...");
	const float createWidth = ImGui::CalcTextSize(createLabel).x + style.FramePadding.x * 2.0f;
	const float width = ImGui::GetContentRegionAvail().x;
	const bool inlineCreate = !g_showThemes && width >= ThemeManager::Constants::PRESET_SEARCH_WIDTH * Util::GetUIScale() + createWidth + style.ItemSpacing.x;
	Util::SearchField("##PresetSearch", searchBuffer,
		T("menu.presets.search", "Search presets..."), inlineCreate ? width - createWidth - style.ItemSpacing.x : -FLT_MIN, true);
	if (!g_showThemes) {
		if (inlineCreate)
			ImGui::SameLine();
		else
			ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - createWidth));
		if (Util::Button(createLabel))
			PresetExportPanel::Open();
	}

	using PresetType = UnifiedPresetCatalog::PresetType;
	const auto typeChip = [](const char* label, std::optional<PresetType> type, bool afterFirst = true) {
		if (afterFirst)
			BrowserUI::SameLineIfFits(BrowserUI::MeasureChip(label, false));
		ImGui::PushID(type ? static_cast<int>(*type) : -1);
		if (BrowserUI::FilterChip("##type", { label }, typeFilter == type && !g_showThemes)) {
			typeFilter = type;
			g_showThemes = false;
		}
		ImGui::PopID();
	};
	const auto labels = PresetFilterLabels();
	typeChip(labels[0], std::nullopt, false);
	typeChip(labels[1], PresetType::E11);
	typeChip(labels[2], PresetType::CS);
	typeChip(labels[3], PresetType::Baseline);
	BrowserUI::SameLineIfFits(BrowserUI::MeasureChip(labels[4], false));
	if (BrowserUI::FilterChip("##themes", { labels[4] }, g_showThemes))
		g_showThemes = true;

	const float actionSize = BrowserUI::IconButtonSize();
	const float actionWidth = actionSize * 2.0f + ImGui::GetStyle().ItemSpacing.x;
	BrowserUI::SameLineIfFits(actionWidth);
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - actionWidth));
	{
		if (BrowserUI::IconButton("##PresetsRefresh", Icons::TI(ICON_TI_REFRESH),
				T("menu.presets.refresh_tooltip", "Rescan unified packs and Effects 11 library presets."))) {
			if (!catalog.Refresh())
				ReportPresetChangeFailure();
			else
				discovered = true;
			ThemeManager::GetSingleton()->RefreshThemes();
		}

		ImGui::SameLine();
		if (BrowserUI::IconButton("##PresetsOpenFolder", Icons::TI(ICON_TI_FOLDER_OPEN),
				g_showThemes ? T("menu.presets.open_theme_folder", "Open Theme Folder") : T("menu.presets.open_folder_tooltip", "Open the unified Presets library folder in Explorer."))) {
			if (g_showThemes)
				OpenThemesFolder();
			else
				catalog.OpenPresetsFolder();
		}
	}
}

void PresetsPageRenderer::RenderBrowser(const ImVec2& size)
{
	if (ImGui::BeginChild("##PresetBrowser", size, true,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
		RenderToolbar();
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();
		if (g_showThemes)
			RenderThemeList(0.0f);
		else
			RenderList();
	}
	ImGui::EndChild();
}

void PresetsPageRenderer::RenderList()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto& theme = globals::menu->GetTheme();
	const float scale = Util::GetUIScale();

	auto indices = catalog.Query(typeFilter, searchBuffer);

	ImGui::BeginChild("##PresetList", ImVec2(0, 0), false);

	if (indices.empty()) {
		ImGui::TextDisabled("%s", T("menu.presets.empty", "No presets found. Drop packs into the Presets folder, install Effects 11 presets, or export from Scene Manager."));
	}

	const float rowPad = ThemeManager::Constants::PRESET_ROW_PADDING * scale;
	const float logoSize = ThemeManager::Constants::PRESET_ROW_LOGO_SIZE * scale;
	const float rowGap = ImGui::GetStyle().ItemSpacing.y;
	const float rowInset = ThemeManager::Constants::PRESET_ROW_INSET * scale;
	const float statusGap = ThemeManager::Constants::PRESET_ROW_STATUS_GAP * scale;
	const float buttonSize = Util::IconButtonSize();
	const float controlsWidth = buttonSize + rowInset;
	const float controlsHeight = buttonSize * 2.0f + ImGui::GetStyle().ItemInnerSpacing.y;
	const float rowWidth = ImGui::GetContentRegionAvail().x;
	const float textWidth = std::max(ImGui::GetFontSize(), rowWidth - logoSize - rowInset * 3.0f - controlsWidth);
	const char* activeLabel = T("menu.presets.active", "Active");
	const char* inactiveLabel = T("common.inactive", "Inactive");
	const char* invalidLabel = T("menu.presets.invalid", "Invalid");
	float bodyHeight;
	float metaHeight;
	{
		MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
		metaHeight = ImGui::GetTextLineHeight();
	}
	float maxBadgesWidth = 0.0f;
	float maxStatusWidth = 0.0f;
	{
		MenuFonts::FontRoleGuard body(Menu::FontRole::Body);
		bodyHeight = ImGui::GetTextLineHeight();
		maxStatusWidth = std::max({ ImGui::CalcTextSize(activeLabel).x, ImGui::CalcTextSize(inactiveLabel).x, ImGui::CalcTextSize(invalidLabel).x });
		for (size_t idx : indices) {
			const auto& pack = catalog.GetPacks()[idx];
			maxBadgesWidth = std::max(maxBadgesWidth, MeasureBackendBadgesWidth(pack.IsE11(), pack.IsCS(), pack.IsBaseline(), true));
		}
	}
	const bool badgesBesideName = textWidth - rowInset - maxBadgesWidth - statusGap - maxStatusWidth >= ImGui::GetFontSize() * kMinRowNameFontSizes;
	const bool statusBesideBadges = badgesBesideName || maxBadgesWidth + statusGap + maxStatusWidth <= textWidth;
	const float bodyLines = badgesBesideName ? 1.0f : statusBesideBadges ? 2.0f :
	                                                                       3.0f;
	const float textHeight = (bodyHeight + rowGap) * bodyLines + metaHeight;
	const float rowHeight = std::max({ logoSize, textHeight, controlsHeight }) + rowPad * 2.0f;
	std::string moveId;
	bool moveRaise = false;

	for (size_t idx : indices) {
		const auto& packId = catalog.GetPacks()[idx].id;
		auto* packPtr = catalog.FindPack(packId);
		if (!packPtr)
			continue;
		auto& pack = *packPtr;
		const bool selected = selectedPackId == pack.id;
		const bool isActive = catalog.IsScenePackEnabled(pack.id) || catalog.IsBaselineEnabled(pack.id);
		const bool canRaise = pack.HasLayers() && catalog.CanMovePack(pack.id, true);
		const bool canLower = pack.HasLayers() && catalog.CanMovePack(pack.id, false);
		const bool reorderable = canRaise || canLower;
		const char* stateLabel = !pack.valid ? invalidLabel : isActive ? activeLabel :
		                                                                 inactiveLabel;
		float stateWidth;
		float trailingWidth;
		{
			MenuFonts::FontRoleGuard body(Menu::FontRole::Body);
			const float badgesWidth = MeasureBackendBadgesWidth(pack.IsE11(), pack.IsCS(), pack.IsBaseline(), true);
			stateWidth = ImGui::CalcTextSize(stateLabel).x;
			trailingWidth = rowInset + badgesWidth + statusGap + stateWidth;
		}

		ImGui::PushID(pack.id.c_str());

		const ImVec2 targetOrigin = ImGui::GetCursorScreenPos();
		const auto rowBounds = Util::Anim::SelectionGlide(ImGui::GetID("##RowPosition"), targetOrigin,
			ImVec2(targetOrigin.x + rowWidth, targetOrigin.y + rowHeight));
		const ImVec2 rowOrigin = rowBounds.min;
		ImGui::SetCursorScreenPos(rowOrigin);
		const bool clicked = Util::RoundedSelectable("##row", selected, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick | ImGuiSelectableFlags_NoPadWithHalfSpacing, ImVec2(rowWidth, rowHeight));
		if (clicked) {
			selectedPackId = pack.id;
			lightboxPackId.clear();
			lightboxImageIndex = -1;
			lightboxSuppressClose = false;
			if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && CanApplyPack(pack))
				RequestApplyPack(pack);
		}

		// Draw contents inside the selectable bounds, then park the cursor past the row so the
		// next selectable cannot overlap this highlight.
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(isActive ? ImGuiCol_Text : ImGuiCol_TextDisabled));

		catalog.EnsureArtwork(pack);
		{
			// Centred in the row: a tall text block (warnings) would otherwise leave the logo hugging the top.
			ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x + rowInset, rowOrigin.y + (rowHeight - logoSize) * 0.5f));
			ImGui::Dummy(ImVec2(logoSize, logoSize));
			ImDrawList* dl = ImGui::GetWindowDrawList();
			const ImVec2 p0 = ImGui::GetItemRectMin();
			const ImVec2 p1 = ImGui::GetItemRectMax();
			const float rounding = ImGui::GetStyle().FrameRounding;
			dl->AddRectFilled(p0, p1, ImGui::GetColorU32(ThemeManager::Constants::PRESET_LOGO_PLACEHOLDER_COLOR), rounding);
			if (pack.logoSRV)
				DrawRoundedImage(dl, reinterpret_cast<ImTextureID>(pack.logoSRV.get()), p0, p1, rounding, ImageFit::Contain,
					ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, isActive ? 1.0f : ImGui::GetStyle().DisabledAlpha)));
		}

		const float textTop = rowOrigin.y + (rowHeight - textHeight) * 0.5f;
		ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x + logoSize + 2.0f * rowInset, textTop));
		ImGui::BeginGroup();
		{
			MenuFonts::FontRoleGuard body(Menu::FontRole::Body);

			// The name gives way to the badges and status, ellipsised so they stay on screen.
			BrowserUI::EllipsizedText(pack.name.c_str(), badgesBesideName ? textWidth - trailingWidth : textWidth,
				ImGui::GetStyleColorVec4(ImGuiCol_Text));

			if (badgesBesideName) {
				const ImVec2 titleMax = ImGui::GetItemRectMax();
				ImGui::SetCursorScreenPos(ImVec2(titleMax.x + rowInset, textTop));
			}
			DrawBackendBadges(pack.IsE11(), pack.IsCS(), pack.IsBaseline(), true, !isActive);
			const float statusRight = rowOrigin.x + rowWidth - rowInset - (reorderable ? controlsWidth : 0.0f);
			const float statusY = statusBesideBadges ? ImGui::GetItemRectMin().y : ImGui::GetCursorScreenPos().y;
			ImGui::SetCursorScreenPos(ImVec2(statusRight - stateWidth, statusY));
			ImGui::TextColored(!pack.valid ? theme.StatusPalette.Error : isActive ? theme.StatusPalette.SuccessColor :
																					ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled),
				"%s", stateLabel);
		}
		{
			MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
			std::string meta;
			if (!pack.author.empty() && !pack.version.empty())
				meta = std::format("{} · v{}", pack.author, pack.version);
			else if (!pack.author.empty())
				meta = pack.author;
			else if (!pack.version.empty())
				meta = std::format("v{}", pack.version);
			else if (pack.source == UnifiedPresetCatalog::SourceKind::Effects11Orphan)
				meta = T("menu.presets.source_e11", "Effects 11 library");
			else if (pack.IsE11())
				meta = T("menu.presets.source_enb", "ENB / Effects 11");
			else if (pack.IsCS())
				meta = T("menu.presets.source_cs", "CS Presets");
			else if (pack.IsBaseline())
				meta = T("menu.presets.source_baseline", "Base Settings");
			if (!meta.empty())
				BrowserUI::EllipsizedText(meta.c_str(), textWidth, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		}
		ImGui::EndGroup();
		ImGui::PopStyleColor();

		if (reorderable) {
			const float x = rowOrigin.x + rowWidth - rowInset - buttonSize;
			if (const auto raise = DrawPriorityActions(ImVec2(x, rowOrigin.y + rowPad), rowHeight - rowPad * 2.0f, canRaise, canLower)) {
				moveId = pack.id;
				moveRaise = *raise;
			}
		}
		ImGui::SetCursorScreenPos(ImVec2(targetOrigin.x, targetOrigin.y + rowHeight + rowGap));
		ImGui::Dummy(ImVec2(0, 0));

		ImGui::PopID();
	}
	if (!moveId.empty() && !catalog.MovePack(moveId, moveRaise))
		ReportPresetChangeFailure();

	ImGui::EndChild();
}

void PresetsPageRenderer::RenderDetail(const ImVec2& size)
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto& theme = globals::menu->GetTheme();
	const ImGuiStyle& style = ImGui::GetStyle();

	Util::Anim::PageFade fade(ImGui::GetID(selectedPackId.c_str()));
	ImGui::BeginChild("##PresetDetail", size, true);

	auto* pack = catalog.FindPack(selectedPackId);
	if (!pack) {
		ImGui::TextDisabled("%s", T("menu.presets.select_prompt", "Select a preset from the list to view details."));
		ImGui::EndChild();
		return;
	}

	catalog.EnsureArtwork(*pack);

	if (lightboxPackId != pack->id) {
		lightboxPackId = pack->id;
		lightboxImageIndex = -1;
		lightboxSuppressClose = false;
	}
	if (lightboxImageIndex >= static_cast<int>(pack->screenshotSRVs.size())) {
		lightboxImageIndex = -1;
		lightboxSuppressClose = false;
	}

	const float badgesWidth = MeasureBackendBadgesWidth(pack->IsE11(), pack->IsCS(), pack->IsBaseline(), false);
	const float posterH = ImGui::GetFrameHeight() * ThemeManager::Constants::PRESET_POSTER_HEIGHT_FRAMES;
	// The poster box takes the cover's aspect (within limits) so the image fills it; no cover keeps the portrait default.
	float posterAspect = ThemeManager::Constants::PRESET_POSTER_ASPECT;
	if (pack->coverSRV)
		posterAspect = std::clamp(TextureAspect(pack->coverSRV.get()),
			ThemeManager::Constants::PRESET_POSTER_MIN_ASPECT, ThemeManager::Constants::PRESET_POSTER_MAX_ASPECT);
	const float posterW = posterH * posterAspect;

	// A narrow pane would leave the title no room beside the badges, so they drop beneath it instead.
	const bool badgesBesideTitle = ImGui::GetContentRegionAvail().x - posterW - badgesWidth - style.ItemSpacing.x * 2.0f >=
	                               ImGui::GetFontSize() * kMinTitleColumnFontSizes;

	// Poster | title+author | badges in one table so pills share a baseline and spacing is style-driven.
	if (ImGui::BeginTable("##PresetDetailHeader", badgesBesideTitle ? 3 : 2,
			ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX)) {
		ImGui::TableSetupColumn("poster", ImGuiTableColumnFlags_WidthFixed, posterW);  // i18n-ignore: layout column, header row is not drawn
		ImGui::TableSetupColumn("title", ImGuiTableColumnFlags_WidthStretch);          // i18n-ignore: layout column, header row is not drawn
		if (badgesBesideTitle)
			ImGui::TableSetupColumn("badges", ImGuiTableColumnFlags_WidthFixed, badgesWidth);  // i18n-ignore: layout column, header row is not drawn

		ImGui::TableNextRow(ImGuiTableRowFlags_None, posterH);
		ImGui::TableSetColumnIndex(0);
		{
			const ImVec2 origin = ImGui::GetCursorScreenPos();
			ImGui::Dummy(ImVec2(posterW, posterH));
			ImDrawList* dl = ImGui::GetWindowDrawList();
			const ImVec2 p1(origin.x + posterW, origin.y + posterH);
			const float rounding = style.FrameRounding;
			// Deliberately the pack's own cover art only - never a screenshot, so this stays a
			// stable "poster" instead of jumping to whatever the filmstrip/hero viewer is showing.
			dl->AddRectFilled(origin, p1,
				ImGui::GetColorU32(ThemeManager::Constants::PRESET_POSTER_PLACEHOLDER_COLOR), rounding);
			if (ID3D11ShaderResourceView* poster = pack->coverSRV.get())
				DrawRoundedImage(dl, reinterpret_cast<ImTextureID>(poster), origin, p1, rounding);
		}

		// Top-aligned rather than centred in the poster's full height.
		const float titleTopPad = 2.0f * Util::GetUIScale();

		ImGui::TableSetColumnIndex(1);
		{
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + titleTopPad);
			ImGui::BeginGroup();
			{
				const auto stage = PresetCompatibility::ReleaseStageFromVersion(pack->version);

				MenuFonts::FontRoleGuard title(Menu::FontRole::Heading);
				ImGui::SetWindowFontScale(1.35f);
				ImGui::TextWrapped("%s", pack->name.c_str());
				if (stage != Feature::ReleaseStage::Release) {
					BrowserUI::SameLineIfFits(FeatureListRenderer::MeasureStageBadge(stage));
					FeatureListRenderer::DrawStageBadge(stage, ImGui::GetTextLineHeight());
				}
				ImGui::SetWindowFontScale(1.0f);
			}
			{
				MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
				std::string metaLine;
				if (!pack->author.empty())
					metaLine += pack->author;
				if (!pack->version.empty()) {
					if (!metaLine.empty())
						metaLine += "  ·  ";
					metaLine += "v" + pack->version;
				}
				DrawPackMetadata(*pack, metaLine);
				if (!pack->nexusUrl.empty()) {
					ImGui::SameLine(0.0f, style.ItemSpacing.x);
					if (Util::LabeledButton("##NexusLink", Icons::TI(ICON_TI_EXTERNAL_LINK)))
						Util::FileHelpers::OpenWithShell(Util::PathHelpers::FromUtf8(pack->nexusUrl));
					Util::AddTooltip(T("menu.presets.nexus_link_tooltip", "Open this preset's Nexus Mods page."));
				}
			}

			if (!badgesBesideTitle && badgesWidth > 0.0f) {
				ImGui::Spacing();
				DrawBackendBadges(pack->IsE11(), pack->IsCS(), pack->IsBaseline(), false);
			}

			ImGui::Spacing();
			DrawPackActions(catalog, *pack);
			ImGui::Spacing();
			DrawPackMessages(catalog, *pack);

			ImGui::EndGroup();
		}

		if (badgesBesideTitle && badgesWidth > 0.0f) {
			ImGui::TableSetColumnIndex(2);
			// Aligned to the title line rather than centred in the whole poster height, now that
			// the title column reads top-down (title, author, actions) instead of floating in the middle.
			const float titleLineH = ImGui::GetTextLineHeight() * 1.35f;
			const float badgeH = ImGui::GetTextLineHeight();
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + titleTopPad + std::max(0.0f, (titleLineH - badgeH) * 0.5f));
			DrawBackendBadges(pack->IsE11(), pack->IsCS(), pack->IsBaseline(), false);
		}

		ImGui::EndTable();
	}

	ImGui::Spacing();

	if (!pack->description.empty()) {
		MenuFonts::FontRoleGuard body(Menu::FontRole::Body);
		ImGui::TextWrapped("%s", pack->description.c_str());
	} else {
		ImGui::TextDisabled("%s", T("menu.presets.no_description", "No description provided."));
	}

	if (pack->hasBaseline)
		DrawBaselineDetails(*pack);

	if (!pack->screenshotSRVs.empty()) {
		ImGui::Spacing();
		ImGui::SeparatorText(T("menu.presets.screenshots", "Screenshots"));
		const float thumb = ImGui::GetFrameHeight() * 4.0f;
		const float thumbH = thumb * (9.0f / 16.0f);
		for (size_t i = 0; i < pack->screenshotSRVs.size(); ++i) {
			if (i > 0)
				BrowserUI::SameLineIfFits(thumb);
			ImGui::PushID(static_cast<int>(i));
			const bool isOpen = static_cast<int>(i) == lightboxImageIndex;
			const bool clicked = ImGui::InvisibleButton("##shot", ImVec2(thumb, thumbH), ImGuiButtonFlags_EnableNav);
			const ImVec2 p0 = ImGui::GetItemRectMin();
			const ImVec2 p1 = ImGui::GetItemRectMax();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			if (pack->screenshotSRVs[i])
				DrawRoundedImage(dl, reinterpret_cast<ImTextureID>(pack->screenshotSRVs[i].get()), p0, p1, style.FrameRounding, ImageFit::Cover);
			if (isOpen || ImGui::IsItemHovered()) {
				const ImU32 border = ImGui::GetColorU32(isOpen ?
															theme.StatusPalette.InfoColor :
															ImGui::GetStyleColorVec4(ImGuiCol_Border));
				dl->AddRect(p0, p1, border, style.FrameRounding, 0, style.FrameBorderSize + (isOpen ? 1.0f : 0.0f));
			}
			if (clicked) {
				lightboxImageIndex = static_cast<int>(i);
				lightboxSuppressClose = true;
			}
			ImGui::PopID();
		}
	}

	ImGui::EndChild();
}

bool PresetsPageRenderer::CloseLightboxIfOpen()
{
	if (lightboxImageIndex < 0)
		return false;
	lightboxImageIndex = -1;
	lightboxSuppressClose = false;
	return true;
}

void PresetsPageRenderer::RenderScreenshotLightbox()
{
	if (lightboxImageIndex < 0)
		return;

	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	auto* pack = catalog.FindPack(selectedPackId);
	if (!pack || lightboxImageIndex >= static_cast<int>(pack->screenshotSRVs.size()) ||
		!pack->screenshotSRVs[static_cast<size_t>(lightboxImageIndex)]) {
		lightboxImageIndex = -1;
		return;
	}

	Util::Anim::PageFade fade(ImGui::GetID(pack->id.c_str()));
	catalog.EnsureArtwork(*pack);

	const ImGuiViewport* viewport = ImGui::GetMainViewport();
	const ImGuiStyle& style = ImGui::GetStyle();
	const int shotCount = static_cast<int>(pack->screenshotSRVs.size());

	// Full-viewport dim layer. Semi-transparent WindowBg lets BackgroundBlur show through.
	ImGui::SetNextWindowPos(viewport->Pos);
	ImGui::SetNextWindowSize(viewport->Size);
	ImGui::SetNextWindowFocus();
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.02f, 0.02f, 0.04f, 0.72f));

	constexpr ImGuiWindowFlags kFlags =
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
		ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoCollapse;

	if (!ImGui::Begin("##PresetScreenshotLightbox", nullptr, kFlags)) {
		ImGui::End();
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(3);
		return;
	}

	const float maxW = viewport->Size.x * 0.8f;
	const float maxH = viewport->Size.y * 0.8f;
	float imgW = maxW;
	float imgH = imgW * (9.0f / 16.0f);
	if (imgH > maxH) {
		imgH = maxH;
		imgW = imgH * (16.0f / 9.0f);
	}

	const ImVec2 imgOrigin(
		viewport->Pos.x + (viewport->Size.x - imgW) * 0.5f,
		viewport->Pos.y + (viewport->Size.y - imgH) * 0.5f);
	const ImVec2 imgEnd(imgOrigin.x + imgW, imgOrigin.y + imgH);

	// Backdrop → image → arrows. AllowOverlap so later items win hover/click over earlier ones;
	// without it, arrow hits land on the image (or image hits on the backdrop) and dismiss.
	ImGui::SetNextItemAllowOverlap();
	ImGui::SetCursorScreenPos(viewport->Pos);
	const bool backdropClicked = ImGui::InvisibleButton("##LightboxBackdrop", viewport->Size);

	ImGui::SetNextItemAllowOverlap();
	ImGui::SetCursorScreenPos(imgOrigin);
	const bool imageClicked = ImGui::InvisibleButton("##LightboxImage", ImVec2(imgW, imgH));
	ImDrawList* dl = ImGui::GetWindowDrawList();
	DrawRoundedImage(dl,
		reinterpret_cast<ImTextureID>(pack->screenshotSRVs[static_cast<size_t>(lightboxImageIndex)].get()),
		imgOrigin, imgEnd, style.FrameRounding);

	bool navigated = false;
	if (shotCount > 1) {
		const float arrowBtn = ImGui::GetFrameHeight() * 1.35f;
		const float midY = imgOrigin.y + imgH * 0.5f;
		const float inset = style.ItemSpacing.x * 2.0f;
		if (DrawCarouselArrow("##LightboxPrev", Icons::TI(ICON_TI_CHEVRON_LEFT),
				ImVec2(imgOrigin.x + inset + arrowBtn * 0.5f, midY), arrowBtn)) {
			lightboxImageIndex = (lightboxImageIndex - 1 + shotCount) % shotCount;
			navigated = true;
		}
		if (DrawCarouselArrow("##LightboxNext", Icons::TI(ICON_TI_CHEVRON_RIGHT),
				ImVec2(imgEnd.x - inset - arrowBtn * 0.5f, midY), arrowBtn)) {
			lightboxImageIndex = (lightboxImageIndex + 1) % shotCount;
			navigated = true;
		}
	}

	// Escape is primarily consumed in Menu::ProcessInputEventQueue via CloseLightboxIfOpen.
	// Suppress click-to-close until the mouse releases so the opening thumb click cannot dismiss it.
	if (lightboxSuppressClose && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
		lightboxSuppressClose = false;

	if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
		lightboxImageIndex = -1;
	else if (!lightboxSuppressClose && !navigated && (imageClicked || backdropClicked))
		lightboxImageIndex = -1;

	ImGui::End();
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(3);
}

void PresetsPageRenderer::OpenExport()
{
	requestedPopup = PresetPopup::Create;
}

void PresetsPageRenderer::OpenContents(const std::string& id)
{
	SceneFilesPanel::OpenForPack(id);
	requestedPopup = PresetPopup::Manage;
}

void PresetsPageRenderer::ShowLibrary()
{
	closePopup = true;
	auto* editor = EditorWindow::GetSingleton();
	if (editor->open)
		editor->ShowMenuBrowser();
	else
		globals::menu->IsEnabled = true;
	globals::menu->SelectFeatureMenu(std::string(MenuPageIds::kPresets));
}

bool PresetsPageRenderer::IsPopupOpen()
{
	return popupOpen || requestedPopup != PresetPopup::None;
}

void PresetsPageRenderer::DismissPopups()
{
	requestedPopup = PresetPopup::None;
	popupOpen = false;
	closePopup = false;
	SceneFilesPanel::Dismiss();
	PresetExportPanel::Dismiss();
	ImGui::ClosePopupToLevel(0, true);
}

void PresetsPageRenderer::DrawPopups()
{
	const auto request = std::exchange(requestedPopup, PresetPopup::None);
	if (request != PresetPopup::None) {
		ImGui::OpenPopup(request == PresetPopup::Create ? kCreatePopup : kManagePopup);
		closePopup = false;
	}
	popupOpen = false;
	bool drewExportDialogs = false;
	for (const auto kind : { PresetPopup::Create, PresetPopup::Manage }) {
		const auto* id = kind == PresetPopup::Create ? kCreatePopup : kManagePopup;
		if (!ImGui::IsPopupOpen(id))
			continue;
		const auto* viewport = ImGui::GetMainViewport();
		const float scale = Util::GetUIScale();
		const ImVec2 maximum(viewport->WorkSize.x - ImGui::GetStyle().WindowPadding.x * 2.0f,
			viewport->WorkSize.y - ImGui::GetStyle().WindowPadding.y * 2.0f);
		if (kind == PresetPopup::Create) {
			ImGui::SetNextWindowSize(ImVec2(std::min(ThemeManager::Constants::PRESET_CREATE_DIALOG_WIDTH * scale, maximum.x), maximum.y));
		} else {
			ImGui::SetNextWindowSize(ImVec2(std::min(ThemeManager::Constants::PRESET_DIALOG_WIDTH * scale, maximum.x),
										 std::min(ThemeManager::Constants::PRESET_DIALOG_HEIGHT * scale, maximum.y)),
				ImGuiCond_Appearing);
			ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), maximum);
		}
		const auto title = std::string(kind == PresetPopup::Create ? T("menu.presets.create", "Create Preset...") :
																	 T("menu.presets.manage_contents", "Manage Preset...")) +
		                   id;
		bool open = true;
		if (auto popup = Util::CenteredPopupModal(title.c_str(), &open, ImGuiWindowFlags_NoResize)) {
			if (kind == PresetPopup::Create) {
				if (ImGui::BeginChild("##PresetAuthoring", ImVec2(0, 0)))
					PresetExportPanel::DrawPage();
				ImGui::EndChild();
				PresetExportPanel::Draw();
				drewExportDialogs = true;
			} else {
				SceneFilesPanel::Draw();
				SceneFilesPanel::DrawConfirmation();
			}
			if (closePopup) {
				ImGui::CloseCurrentPopup();
				open = false;
				closePopup = false;
			}
			popupOpen |= open;
		}
	}
	if (!drewExportDialogs)
		PresetExportPanel::Draw();
}

void PresetsPageRenderer::DrawAutoApplyCheckbox()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	bool automatic = catalog.GetAutomaticPresets();
	ImGui::BeginGroup();
	bool changed = ImGui::Checkbox("##AutomaticPresets", &automatic);
	ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
	ImGui::AlignTextToFramePadding();
	ImGui::TextWrapped("%s", T("menu.presets.auto_apply", "Automatically Apply Presets at Startup"));
	if (ImGui::IsItemClicked()) {
		automatic = !automatic;
		changed = true;
	}
	ImGui::EndGroup();
	if (changed && !catalog.SetAutomaticPresets(automatic))
		ReportPresetChangeFailure();
}

void PresetsPageRenderer::Render()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	// The menu can open while the game is still loading; that scan could not look up plugins or forms.
	static bool scannedWithLoadOrder = false;
	const bool loadOrderKnown = PresetCompatibility::IsLoadOrderKnown();
	if (!discovered || (!scannedWithLoadOrder && loadOrderKnown)) {
		scannedWithLoadOrder = loadOrderKnown;
		catalog.Discover(false);
		discovered = true;
		if (selectedPackId.empty() && !catalog.GetActivePackId().empty())
			selectedPackId = catalog.GetActivePackId();
		else if (selectedPackId.empty() && !catalog.GetPacks().empty())
			selectedPackId = catalog.GetPacks().front().id;
	}
	if (!duplicatedPackId.empty()) {
		catalog.Discover(false);
		searchBuffer.clear();
		typeFilter.reset();
		g_showThemes = false;
		selectedPackId = std::exchange(duplicatedPackId, {});
	}

	ImGui::BeginChild("PresetsPage", ImVec2(0, 0), false);
	DrawAutoApplyCheckbox();

	{
		const float scale = Util::GetUIScale();
		const float width = ImGui::GetContentRegionAvail().x;
		const auto labels = PresetFilterLabels();
		float toolbarWidth = BrowserUI::IconButtonSize() * 2.0f + ImGui::GetStyle().ItemSpacing.x * (labels.size() + 1) +
		                     ImGui::GetStyle().WindowPadding.x * 2.0f + ImGui::GetStyle().CellPadding.x * 2.0f;
		for (const auto* label : labels)
			toolbarWidth += BrowserUI::MeasureChip(label, false);
		const float listWidth = std::clamp(std::max(width * ThemeManager::Constants::PRESET_LIST_WIDTH_RATIO, toolbarWidth),
			ThemeManager::Constants::PRESET_LIST_MIN_WIDTH * scale, std::max(ThemeManager::Constants::PRESET_LIST_MAX_WIDTH * scale, toolbarWidth));
		const float detailWidth = std::max(ImGui::GetFontSize(), width - listWidth - ImGui::GetStyle().ItemSpacing.x) / scale;
		BrowserUI::SplitPane({ "##PresetSplitProportional", ThemeManager::Constants::PRESET_BROWSER_MIN_WIDTH, detailWidth,
								 ThemeManager::Constants::PRESET_STACKED_LIST_RATIO, true },
			stackedListRatio, RenderBrowser, [](const ImVec2& size) {
				if (g_showThemes)
					RenderThemeDetail(size);
				else
					RenderDetail(size);
			});
	}

	ImGui::EndChild();

	RenderScreenshotLightbox();

	if (applyConfirmation.Draw()) {
		if (const auto* pack = catalog.FindPack(pendingApplyPackId))
			ApplyPack(*pack);
	}
	if (!applyConfirmation.IsOpen())
		pendingApplyPackId.clear();
	if (deleteConfirmation.Draw()) {
		deleteFailed = !catalog.DeletePack(pendingDeletePackId);
		if (!deleteFailed)
			selectedPackId.clear();
	}

	DrawDuplicateModal();
}

void PresetsPageRenderer::RenderThemeList(float width)
{
	auto* themeManager = ThemeManager::GetSingleton();
	const auto& selectedPreset = globals::menu->GetSettings().SelectedThemePreset;
	const float scale = Util::GetUIScale();
	const float rowPad = ThemeManager::Constants::PRESET_ROW_PADDING * scale;
	const float rowInset = ThemeManager::Constants::PRESET_ROW_INSET * scale;
	const float logoSize = ThemeManager::Constants::PRESET_ROW_LOGO_SIZE * scale;
	const std::string query = Util::FoldForSearch(searchBuffer);

	ImGui::BeginChild("##ThemeList", ImVec2(width, 0), true);

	if (g_selectedTheme.empty())
		g_selectedTheme = selectedPreset;
	for (const auto& info : themeManager->GetThemes()) {
		if (!info.isValid || (!query.empty() && Util::FoldForSearch(info.displayName).find(query) == std::string::npos))
			continue;
		ImGui::PushID(info.name.c_str());
		const ImVec2 rowOrigin = ImGui::GetCursorScreenPos();
		const float textWidth = std::max(ImGui::GetFontSize(), ImGui::GetContentRegionAvail().x - logoSize - rowInset * 2.0f);
		const bool active = info.name == selectedPreset;
		const char* activeLabel = T("menu.presets.active", "Active");
		const float statusGap = ThemeManager::Constants::PRESET_ROW_STATUS_GAP * scale;
		const bool inlineStatus = ImGui::CalcTextSize(info.displayName.c_str()).x + statusGap + ImGui::CalcTextSize(activeLabel).x <= textWidth;
		float textHeight = ImGui::CalcTextSize(info.displayName.c_str(), nullptr, false, textWidth).y;
		if (active && !inlineStatus)
			textHeight += ImGui::GetTextLineHeightWithSpacing();
		{
			MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
			textHeight += ImGui::GetStyle().ItemSpacing.y + ImGui::CalcTextSize(info.author.c_str(), nullptr, false, textWidth).y;
		}
		const float rowHeight = std::max(logoSize, textHeight) + rowPad * 2.0f;
		if (Util::Selectable("##row", g_selectedTheme == info.name, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0, rowHeight))) {
			g_selectedTheme = info.name;
			if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
				globals::menu->LoadThemePreset(info.name);
		}
		ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x + rowInset, rowOrigin.y + rowPad));
		DrawThemeLogo(info, logoSize);
		ImGui::SameLine(0.0f, rowInset);
		ImGui::BeginGroup();
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + textWidth);
		ImGui::TextWrapped("%s", info.displayName.c_str());
		if (active) {
			if (inlineStatus)
				ImGui::SameLine(0.0f, statusGap);
			ImGui::TextColored(globals::menu->GetTheme().StatusPalette.SuccessColor, "%s", T("menu.presets.active", "Active"));
		}
		{
			MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
			Util::Text::WrappedDisabled("%s", info.author.c_str());
		}
		ImGui::PopTextWrapPos();
		ImGui::EndGroup();
		ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x, rowOrigin.y + rowHeight + ImGui::GetStyle().ItemSpacing.y));
		ImGui::Dummy(ImVec2(0, 0));
		ImGui::PopID();
	}
	ImGui::EndChild();
}

void PresetsPageRenderer::RenderThemeDetail(const ImVec2& size)
{
	auto* themeManager = ThemeManager::GetSingleton();
	ImGui::BeginChild("##ThemeDetail", size, true);
	const auto* info = themeManager->GetThemeInfo(g_selectedTheme);
	if (!info) {
		ImGui::TextDisabled("%s", T("menu.presets.select_theme_prompt", "Select a theme from the list to view details."));
		ImGui::EndChild();
		return;
	}

	const float posterSize = ImGui::GetFrameHeight() * ThemeManager::Constants::PRESET_POSTER_HEIGHT_FRAMES;
	DrawThemeLogo(*info, std::min(posterSize, ImGui::GetContentRegionAvail().x));
	BrowserUI::SameLineIfFits(ImGui::CalcTextSize(info->displayName.c_str()).x);
	ImGui::BeginGroup();
	{
		MenuFonts::FontRoleGuard title(Menu::FontRole::Heading);
		ImGui::TextWrapped("%s", info->displayName.c_str());
	}
	{
		MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
		const std::string meta = info->version.empty() ? info->author : std::format("{} \xC2\xB7 v{}", info->author, info->version);
		Util::Text::WrappedDisabled("%s", meta.c_str());
	}
	ImGui::EndGroup();

	ImGui::Spacing();
	if (!info->description.empty())
		ImGui::TextWrapped("%s", info->description.c_str());
	ImGui::Spacing();

	const bool active = globals::menu->GetSettings().SelectedThemePreset == info->name;
	{
		Util::DisableGuard disabled(active);
		if (BrowserUI::FilterChip("##ApplyTheme", { T("menu.presets.apply_theme", "Apply Theme") }, active))
			globals::menu->LoadThemePreset(info->name);
	}
	ImGui::SameLine();
	if (BrowserUI::IconButton("##OpenThemes", Icons::TI(ICON_TI_FOLDER_OPEN), T("menu.presets.open_theme_folder", "Open Theme Folder"))) {
		OpenThemesFolder();
	}
	if (active) {
		MenuFonts::FontRoleGuard sub(Menu::FontRole::Subtext);
		ImGui::TextColored(globals::menu->GetTheme().StatusPalette.SuccessColor, "%s", T("menu.presets.active_theme", "This is the current menu theme."));
	}
	ImGui::EndChild();
}

void PresetsPageRenderer::RequestDuplicate(const UnifiedPresetCatalog::PackInfo& pack)
{
	RequestDuplicatePack(pack);
}

void PresetsPageRenderer::DrawDuplicateModal()
{
	if (duplicateModal.IsActive()) {
		const auto title = std::format("{}{}", T("menu.presets.duplicate", "Duplicate Preset"), kDuplicatePopupId);
		duplicateModal.Draw(title.c_str(), ImGui::GetFontSize() * kDuplicateModalWidthEm, DrawDuplicateContents);
	}
}
