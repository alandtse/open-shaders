
#pragma once
#include "CSEditor/UndoHistory.h"
#include "Feature.h"
#include "Menu/FontAtlasState.h"
#include "Menu/IconLoader.h"
#include "Menu/MenuShortcuts.h"
#include "Menu/ThemeManager.h"
#include "Utils/Input.h"
#include "Utils/RenderTaskQueue.h"
#include "Utils/Serialize.h"
#include "Utils/TabLabel.h"
#include "Utils/UISurface.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <dxgi1_4.h>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <winrt/base.h>

using json = nlohmann::json;

struct ImFont;

class Menu
{
public:
	/**
	 * @brief Semantic font roles for hierarchical UI typography
	 *
	 * FONT ROLE SYSTEM:
	 * =================
	 * Replaces legacy single-font approach with semantic typography system.
	 * Each role can use different font family, style, and size scaling.
	 *
	 * Roles:
	 * - Body (0):       Default UI text, setting labels, general content
	 * - Heading (1):    Feature section headers
	 * - Subheading (2): Subsection headers within features
	 * - Subtitle (3):   Secondary descriptive text, tooltips
	 *
	 * Theme JSON Configuration:
	 * "FontRoles": [
	 *   { "Family": "Jost", "Style": "Regular", "File": "Jost/Jost-Regular.ttf", "SizeScale": 1.0 },
	 *   { "Family": "Jost", "Style": "Regular", "File": "Jost/Jost-Regular.ttf", "SizeScale": 1.0 },
	 *   { "Family": "Jost", "Style": "Regular", "File": "Jost/Jost-Regular.ttf", "SizeScale": 1.0 },
	 *   { "Family": "Jost", "Style": "Regular", "File": "Jost/Jost-Regular.ttf", "SizeScale": 1.0 }
	 * ]
	 *
	 * SizeScale multiplies the base FontSize for each role.
	 * Example: FontSize=27, Heading SizeScale=1.05 â†’ 28.35px rendered size
	 *
	 * Migration from Legacy:
	 * Old "FontName" field auto-populates Body role on theme load.
	 * Themes without FontRoles get defaults (Jost family).
	 */
	enum class FontRole : std::uint8_t
	{
		Body = 0,    // Default UI text
		Title,       // Feature and page titles
		Heading,     // Section headers (tabs, category labels)
		Subheading,  // Subsection headers (feature names, separators)
		Subtext,     // Smaller secondary text (descriptions, about content)
		Count        // Total number of roles
	};

	struct FontRoleDescriptor
	{
		std::string_view key;
		std::string_view displayName;
		float defaultScale;
	};

	static inline constexpr std::array<FontRoleDescriptor, static_cast<size_t>(FontRole::Count)> FontRoleDescriptors = {
		FontRoleDescriptor{ "Body", "Body Text", 1.0f },
		FontRoleDescriptor{ "Title", "Title", 1.0f },
		FontRoleDescriptor{ "Heading", "Headings", 1.0f },
		FontRoleDescriptor{ "Subheading", "Subheadings", 1.0f },
		FontRoleDescriptor{ "Subtext", "Subtext", 0.9f }
	};

	/** @brief Gets the serialization key for a font role */
	static constexpr std::string_view GetFontRoleKey(FontRole role)
	{
		return FontRoleDescriptors[static_cast<size_t>(role)].key;
	}

	/** @brief Gets the human-readable display name for a font role */
	static constexpr std::string_view GetFontRoleDisplayName(FontRole role)
	{
		return FontRoleDescriptors[static_cast<size_t>(role)].displayName;
	}

	/** @brief Gets the default size scale multiplier for a font role */
	static constexpr float GetFontRoleDefaultScale(FontRole role)
	{
		return FontRoleDescriptors[static_cast<size_t>(role)].defaultScale;
	}

	/**
	 * @brief Resolves a serialization key string to a FontRole enum value.
	 * @param key The key string to look up (e.g. "Body", "Heading").
	 * @return The matching FontRole, or std::nullopt if not found.
	 */
	static std::optional<FontRole> ResolveFontRole(std::string_view key);

	~Menu();
	Menu(const Menu&) = delete;
	Menu& operator=(const Menu&) = delete;

	/** @brief Gets the singleton Menu instance */
	static Menu* GetSingleton()
	{
		static Menu menu;
		return &menu;
	}

	bool initialized = false;
	bool IsEnabled = false;

	/** @brief Whether the main menu is open. */
	bool IsOpen() const { return IsEnabled; }
	/** @brief Opens the main menu. */
	void Open();
	/** @brief Closes the main menu and saves the State::SELF_SAVING_SETTINGS that changed. */
	void Close();
	float openFade = 0.0f;  // 0 = closed, 1 = fully open; eased toward IsOpen() each frame

	/** @brief Eases openFade toward IsOpen(), or snaps to it when the menu fade setting is off. */
	void UpdateOpenFade(float deltaTime);
	/** @brief Whether the main menu draws its authored background and blur. */
	bool IsBackgroundVisible() const { return backgroundVisible; }
	/** @brief Whether the current menu draw uses the temporary transparent-background view. */
	bool IsBackgroundPeekActive() const { return backgroundPeekActive; }
	/** @brief Toggles temporary game visibility without changing theme or saved settings. */
	void ToggleBackgroundVisibility() { backgroundVisible = !backgroundVisible; }

	/** @brief Loads menu settings from JSON, including legacy migration */
	void Load(json& o_json);
	/** @brief Saves menu settings to JSON */
	void Save(json& o_json);
	/** @brief Overlays validated scalar or combo input bindings onto serialized menu defaults. */
	static void OverlayInputSettings(json& merged, const json& defaults, const json& userSettings);

	/** @brief Loads theme settings from a JSON object */
	void LoadTheme(json& o_json);
	/** @brief Saves current theme settings to a JSON object */
	void SaveTheme(json& o_json);

	// Multi-theme support
	std::vector<std::string> DiscoverThemes();
	/**
	 * @brief Loads a theme preset by name from the themes directory.
	 * @param themeName Name of the theme file (without extension).
	 * @return True if the theme was loaded successfully.
	 */
	bool LoadThemePreset(const std::string& themeName);
	/** @brief Creates built-in default theme files if they don't exist */
	void CreateDefaultThemes();

	/** @brief Initializes ImGui, loads fonts/icons, and sets up the rendering backend */
	void Init();
	/** @brief Draws the main settings window with all tabs and feature panels */
	void DrawSettings();
	/** @brief Draws menu pages in the editor's sidebar layout without a header or footer. */
	void DrawEditorSettings(bool resetLayout);
	/** @brief Draws the embedded menu's actions around its browser mode controls. */
	void DrawEditorMenuHeader(const std::function<void()>& drawModes);

	/**
	 * @brief Programmatically set the settings menu visibility (open/close/toggle).
	 *
	 * Mirrors the ToggleKey hotkey: honours the first-time-setup guard and clears
	 * stale ImGui input on open. Touches the ImGui context and the `IsEnabled` flag
	 * the render thread owns, so it is **render/UI thread only** â€” call it from the
	 * render loop (as the ToggleKey path does), not the game/main thread. Off-thread
	 * callers (e.g. devbench) must use RequestVisibility instead.
	 * @param a_visible Desired visibility.
	 * @return The resulting visibility (may stay false if first-time setup is pending).
	 */
	bool SetVisible(bool a_visible);

	/// Off-thread visibility request, applied on the render thread next frame (see RequestVisibility).
	enum class VisibilityRequest : int
	{
		None = 0,
		Open,
		Close,
		Toggle
	};

	/**
	 * @brief Thread-safe entry point for off-thread callers to change menu visibility.
	 *
	 * Records an atomic request that the render loop (ProcessInputEventQueue) consumes
	 * and applies via SetVisible on the render thread â€” so the ImGui access stays on
	 * the thread that owns the context. Safe to call from any thread (e.g. devbench's
	 * listener thread); the change takes effect on the next rendered frame. Absolute
	 * open/close is last-writer-wins; toggles accumulate (count) so rapid sub-frame
	 * toggles aren't collapsed.
	 */
	void RequestVisibility(VisibilityRequest a_request)
	{
		if (a_request == VisibilityRequest::Toggle)
			pendingToggleCount.fetch_add(1, std::memory_order_relaxed);
		else if (a_request != VisibilityRequest::None)
			pendingAbsolute.store(a_request, std::memory_order_relaxed);  // Open or Close
	}

	/** @brief Thread-safe navigation request for off-thread callers (e.g. devbench):
	 *  SelectFeatureMenu itself is render-thread-only, so this stages the name and
	 *  ProcessInputEventQueue hands it off next frame. */
	void RequestFeatureMenu(std::string a_featureName)
	{
		std::lock_guard<std::mutex> lock(offThreadFeatureSelectionMutex);
		offThreadFeatureSelection = std::move(a_featureName);
	}

	/** @brief Thread-safe request to select a tab by its label (see Util::SelectTabByLabel) once the
	 *  menu draws it; ProcessInputEventQueue hands it to the render thread. A request that finds no
	 *  tab within kPendingTabFrames menu frames is dropped with a warning. */
	void RequestTab(std::string a_label)
	{
		std::lock_guard<std::mutex> lock(offThreadTabMutex);
		offThreadTab = std::move(a_label);
	}

	/** @brief Returns true and drops the pending tab request when it names @p tabName, for pages that
	 *  select panels without a tab bar. Render thread only. */
	bool ConsumeTabRequest(std::string_view tabName)
	{
		if (pendingTab.empty() || !Util::TabLabelMatches(tabName, pendingTab))
			return false;
		pendingTab.clear();
		return true;
	}

	/** @brief Selects a path through nested tabs on the render thread. */
	void RequestTabs(std::vector<std::string> labels)
	{
		pendingTabPath = std::move(labels);
		pendingTabFramesLeft = kPendingTabFrames;
	}

	/** @brief Queues sidebar visibility for the render thread without saving settings. */
	void RequestSidebarVisibility(bool visible)
	{
		pendingSidebarVisibility.store(visible ? 1 : 0, std::memory_order_relaxed);
	}

	/** @brief Queues an owning-thread operation before the next UI frame, including when the menu is hidden. */
	void RequestRenderTask(std::function<void()> task)
	{
		renderTasks.Enqueue(std::move(task));
	}

	/** @brief Runs a_action when the named persisted hotkey fires, so a feature can own a binding the menu stores. */
	void BindHotkeyAction(std::string_view a_key, std::function<void()> a_action);

	/** @brief Render-thread state for the sliding navigation sidebar. */
	struct SidebarState
	{
		bool visible = true;
		float progress = 1.0f;
		float width = 0.0f;
		float contentWidth = 0.0f;
		float availableWidth = 0.0f;
		float widthRatio = ThemeManager::Constants::AUTOHIDE_PANEL_WIDTH_RATIO;
		float windowOffset = 0.0f;
	};

	/** @brief Render-thread animation and expanded-width state for menu navigation. */
	[[nodiscard]] SidebarState& GetSidebarState(bool editorLayout = false) { return editorLayout ? editorSidebar : sidebar; }

	/** @brief Draws the in-game performance/debug overlay */
	void DrawOverlay();
	/** @brief Draws the detached weather details editor window */

	/** @brief Translates raw Skyrim input events into the internal key event queue */
	void ProcessInputEvents(RE::InputEvent* const* a_events);
	/** Records the raw DirectInput mouse-wheel delta before Skyrim reduces it to pseudo-buttons. */
	void RecordDirectInputWheelDelta(std::int32_t delta);
	/** @brief Returns true if the menu should consume all input (menu open or capturing hotkey) */
	bool ShouldSwallowInput();
	/** @brief Keeps Skyrim's AFK vanity camera off while any CS UI is open (settings, editor, first-time setup). */
	void SyncVanityCamera();
	/** @brief Returns true if the free camera preview is in flying mode */
	bool IsPreviewFlying();
	/**
	 * @brief Claims the Escape press ImGui reports this frame for a widget, such as a search field
	 * clearing its text or a popup closing, so the same press does not also close the CS Editor or
	 * this menu when the key is released.
	 */
	void ConsumeEscape() { escapeConsumed = true; }
	/** @brief Drops menu history after saved settings are reloaded. */
	void ClearUndoHistory();
	/** @brief Registers a target with the OS Menu history before drawing its UI. */
	void WatchUndoTarget(UndoHistory::Target target) { GetUndoHistory().Watch(std::move(target), ImGui::GetFrameCount()); }
	/** @brief History owned by the standalone or hosted OS Menu. */
	UndoHistory& GetUndoHistory() { return undoHistory; }
	/** @brief Read-only history owned by the standalone or hosted OS Menu. */
	const UndoHistory& GetUndoHistory() const { return undoHistory; }
	/** @brief Watches feature edits in the OS Menu history. */
	void WatchFeatureUndo(Feature* feature);
	/** @brief Queues an undo of the newest change, applied before the next frame draws, as Ctrl+Z does. */
	void RequestUndo() { pendingUndo = UndoRequest::Undo; }
	/** @brief Queues a redo of the newest undone change, as Ctrl+Y does. */
	void RequestRedo() { pendingUndo = UndoRequest::Redo; }
	/** @brief Whether the OS Menu history has a change to undo. */
	bool CanUndo() const { return GetUndoHistory().CanUndo(); }
	/** @brief Whether the OS Menu history has an undone change to redo. */
	bool CanRedo() const { return GetUndoHistory().CanRedo(); }
	/**
	 * @brief Reads and clears the claim made by ConsumeEscape().
	 * @return True when a widget claimed the Escape press being released.
	 */
	bool TakeConsumedEscape() { return std::exchange(escapeConsumed, false); }
	/**
	 * @brief Builds a deterministic string signature from current font configuration.
	 * @param baseFontSize The base pixel size before per-role scaling.
	 * @return A signature string used to detect when fonts need reloading.
	 */
	std::string BuildFontSignature(float baseFontSize) const;

public:
	// Input handling flags (made public for InputEventHandler access)
	bool settingToggleKey = false;
	bool settingSkipCompilationKey = false;
	bool settingsEffectsToggle = false;
	bool settingOverlayToggleKey = false;
	bool settingShaderBlockPrevKey = false;  // Debug: capture shader block prev key
	bool settingShaderBlockNextKey = false;  // Debug: capture shader block next key
	bool settingCSEditorToggleKey = false;   // CS Editor toggle key
	bool settingScreenshotKey = false;       // Screenshot capture key
	bool settingEffects11ToggleKey = false;  // Effects 11 toggle key
	bool settingEffects11EditorKey = false;  // Effects 11 editor key

	// Deferred reload systems (public for SettingsTabRenderer access)
	bool pendingCursorReload = false;

private:
	// Off-thread visibility requests, consumed on the render thread in
	// ProcessInputEventQueue (see RequestVisibility). Private so callers go through the
	// thread-safe API rather than writing these directly. Absolute open/close is
	// last-writer-wins; toggles accumulate so rapid sub-frame toggles aren't dropped.
	std::atomic<VisibilityRequest> pendingAbsolute{ VisibilityRequest::None };  // None/Open/Close
	std::atomic<unsigned int> pendingToggleCount{ 0 };
	std::atomic<int> pendingSidebarVisibility{ -1 };
	Util::RenderTaskQueue renderTasks;

	// Off-thread feature-menu selection request (see RequestFeatureMenu), drained into
	// pendingFeatureSelection on the render thread in ProcessInputEventQueue.
	std::mutex offThreadFeatureSelectionMutex;
	std::string offThreadFeatureSelection;

	std::mutex offThreadTabMutex;
	std::string offThreadTab;
	std::string pendingTab;
	std::vector<std::string> pendingTabPath;
	std::string featureSearch;
	uint32_t pendingTabFramesLeft = 0;
	/** @brief Frames a RequestTab keeps looking for its tab: a tab inside another tab only draws once that one is selected. */
	static constexpr uint32_t kPendingTabFrames = 600;

public:
	// Display size tracking for cross-session resolution change detection
	float2 lastDisplaySize{};
	bool resetLayout = false;

	// Used for resetting input keys to solve alt-tab stuck issue
	std::atomic<bool> focusChanged = false;
	/** @brief Called on window focus change to reset stuck modifier key state */
	void OnFocusChanged();

	struct Constants
	{
		static constexpr std::uint16_t KEY_PRESSED_MASK = 0x8000;
		static constexpr float VANITY_CAMERA_DELAY_SECONDS = 10000.0f;
	};

	struct ThemeSettings
	{
		struct FontRoleSettings
		{
			std::string Family;
			std::string Style;
			std::string File;
			float SizeScale = 1.0f;
		};

		float FontSize = ThemeManager::Constants::DEFAULT_FONT_SIZE;
		std::string FontName = "Jost/Jost-Regular.ttf";  // Default font file name (legacy)
		// Keep raw runtime check for ctor-time default before globals::ReInit().
		float GlobalScale = REL::Module::IsVR() ? -0.5f : 0.f;  // exponential
		std::array<FontRoleSettings, static_cast<size_t>(FontRole::Count)> FontRoles = []() {
			std::array<FontRoleSettings, static_cast<size_t>(FontRole::Count)> roles{};
			auto setRole = [&roles](FontRole role, std::string family, std::string style, std::string file, float sizeScale) {
				auto index = static_cast<size_t>(role);
				roles[index].Family = std::move(family);
				roles[index].Style = std::move(style);
				roles[index].File = std::move(file);
				roles[index].SizeScale = sizeScale;
			};

			setRole(FontRole::Body, "Jost", "Regular", "Jost/Jost-Regular.ttf", 1.0f);
			setRole(FontRole::Title, "Jost", "Regular", "Jost/Jost-Regular.ttf", 1.0f);
			setRole(FontRole::Heading, "Jost", "Regular", "Jost/Jost-Regular.ttf", 1.0f);
			setRole(FontRole::Subheading, "Jost", "Regular", "Jost/Jost-Regular.ttf", 1.0f);
			setRole(FontRole::Subtext, "Jost", "Regular", "Jost/Jost-Regular.ttf", 0.9f);

			return roles;
		}();

		bool UseSimplePalette = false;    // DEPRECATED: No longer affects behavior. UI now shows both Simple and Advanced controls.
		bool UseMonochromeIcons = false;  // whether to use monochrome (white) action icons with text color tinting
		bool ShowActionIcons = true;
		bool UseMonochromeLogo = false;     // whether to use monochrome CS logo
		bool ShowFooter = true;             // whether to show the status bar (status, GPU, game version) at the bottom
		bool CenterHeader = false;          // whether to center the header title and logo
		float TooltipHoverDelay = 0.5f;     // tooltip hover delay in seconds
		bool BackgroundBlurEnabled = true;  // enable background blur effect
		bool MenuFadeEnabled = true;        // fade the menu in and out when it is toggled
		bool UseCustomCursor = true;        // use theme cursor images instead of default ImGui cursors (each bundled theme ships a set)
		struct CursorImageSettings
		{
			std::string File;
			float HotspotX = 0.0f;
			float HotspotY = 0.0f;
		};
		struct CursorSettings
		{
			float Scale = 1.0f;
			std::string File;  // legacy arrow file (migrated into Types[Arrow] on load)
			float HotspotX = 0.0f;
			float HotspotY = 0.0f;
			std::array<CursorImageSettings, ImGuiMouseCursor_COUNT> Types = {};
		} Cursor;
		// Scrollbar opacity settings
		struct ScrollbarOpacitySettings
		{
			float Background = 0.0f;     // Background of the scrollbar area
			float Thumb = 0.5f;          // The draggable thumb/grip
			float ThumbHovered = 0.75f;  // Thumb when hovered
			float ThumbActive = 0.9f;    // Thumb when being dragged
		} ScrollbarOpacity;
		Util::Surface::Settings Surfaces;  // per-role look of the menu's flat surfaces (Home cards, toasts, palette, nav)
		struct PaletteColors
		{
			ImVec4 Background{ 0.10f, 0.10f, 0.10f, 0.80f };
			ImVec4 Text{ 1.0f, 1.0f, 1.0f, 1.0f };
			// Separated border controls for better theming granularity
			ImVec4 WindowBorder{ 0.5f, 0.5f, 0.5f, 0.8f };  // Outer window borders
			ImVec4 FrameBorder{ 0.4f, 0.4f, 0.4f, 0.7f };   // Button, slider, input field borders
			ImVec4 Separator{ 0.5f, 0.5f, 0.5f, 0.6f };     // Internal separators and dividers
			ImVec4 ResizeGrip{ 0.6f, 0.6f, 0.6f, 0.8f };    // Window resize grips
		} Palette;
		struct StatusPaletteColors
		{
			ImVec4 Disable{ 0.5f, 0.5f, 0.5f, 1.0f };
			ImVec4 Error{ 1.0f, 0.4f, 0.4f, 1.0f };
			ImVec4 Warning{ 1.0f, 0.6f, 0.2f, 1.0f };
			ImVec4 RestartNeeded{ 0.45f, 0.78f, 0.48f, 1.0f };
			ImVec4 CurrentHotkey{ 1.0f, 1.0f, 0.0f, 1.0f };
			ImVec4 SuccessColor{ 0.32f, 0.68f, 0.42f, 1.0f };
			ImVec4 InfoColor{ 0.2f, 0.6f, 1.0f, 1.0f };
		} StatusPalette;
		struct FeatureHeadingColors
		{
			ImVec4 ColorDefault{ 0.8f, 0.8f, 0.8f, 1.0f };
			ImVec4 ColorHovered{ 0.6f, 0.6f, 0.6f, 1.0f };
			float MinimizedFactor = 0.7f;    // 70% of original alpha for when the header is minimized
			float FeatureTitleScale = 1.5f;  // Scale multiplier for feature title text in settings tab
		} FeatureHeading;

		ImGuiStyle Style = []() {
			ImGuiStyle style = {};
			style.WindowBorderSize = 2.0f;
			style.ChildBorderSize = 0.0f;
			style.FrameBorderSize = 1.0f;
			style.WindowPadding = { 8.0f, 8.0f };
			style.WindowRounding = 12.0f;
			style.IndentSpacing = 8.0f;
			style.FramePadding = { 8.0f, 4.0f };
			style.CellPadding = { 8.0f, 2.0f };
			style.ItemSpacing = { 4.0f, 8.0f };
			style.FrameRounding = 4.0f;
			style.TabRounding = 4.0f;
			style.ScrollbarRounding = 9.0f;
			style.ScrollbarSize = 12.0f;
			style.GrabRounding = 3.0f;
			style.GrabMinSize = 12.0f;
			return std::move(style);
		}();
		// Theme by @Maksasj, edited by FiveLimbedCat
		// url: https://github.com/ocornut/imgui/issues/707#issuecomment-1494706165
		// Entries ordered to match imgui 1.92+ ImGuiCol_ enum (62 entries).
		// 7 new slots were inserted in the middle of the 1.90 enum; all subsequent
		// indices shifted â€” corrected here to prevent colour mismatches.
		std::array<ImVec4, ImGuiCol_COUNT> FullPalette = {
			ImVec4(0.9f, 0.9f, 0.9f, 0.9f),      // [0]  Text
			ImVec4(0.6f, 0.6f, 0.6f, 1.0f),      // [1]  TextDisabled
			ImVec4(0.1f, 0.1f, 0.15f, 1.0f),     // [2]  WindowBg
			ImVec4(0.0f, 0.0f, 0.0f, 0.0f),      // [3]  ChildBg
			ImVec4(0.05f, 0.05f, 0.1f, 0.85f),   // [4]  PopupBg
			ImVec4(0.7f, 0.7f, 0.7f, 0.65f),     // [5]  Border
			ImVec4(0.0f, 0.0f, 0.0f, 0.0f),      // [6]  BorderShadow
			ImVec4(0.0f, 0.0f, 0.0f, 1.0f),      // [7]  FrameBg
			ImVec4(0.9f, 0.8f, 0.8f, 0.4f),      // [8]  FrameBgHovered
			ImVec4(0.9f, 0.65f, 0.65f, 0.45f),   // [9]  FrameBgActive
			ImVec4(0.0f, 0.0f, 0.0f, 0.83f),     // [10] TitleBg
			ImVec4(0.0f, 0.0f, 0.0f, 0.87f),     // [11] TitleBgActive
			ImVec4(0.4f, 0.4f, 0.8f, 0.2f),      // [12] TitleBgCollapsed
			ImVec4(0.01f, 0.01f, 0.02f, 0.8f),   // [13] MenuBarBg
			ImVec4(0.2f, 0.25f, 0.3f, 0.6f),     // [14] ScrollbarBg
			ImVec4(0.55f, 0.53f, 0.55f, 0.51f),  // [15] ScrollbarGrab
			ImVec4(0.56f, 0.56f, 0.56f, 1.0f),   // [16] ScrollbarGrabHovered
			ImVec4(0.56f, 0.56f, 0.56f, 0.91f),  // [17] ScrollbarGrabActive
			ImVec4(0.9f, 0.9f, 0.9f, 0.83f),     // [18] CheckMark
			ImVec4(0.7f, 0.7f, 0.7f, 0.62f),     // [19] SliderGrab
			ImVec4(0.3f, 0.3f, 0.3f, 0.84f),     // [20] SliderGrabActive
			ImVec4(0.48f, 0.72f, 0.89f, 0.49f),  // [21] Button
			ImVec4(0.5f, 0.69f, 0.99f, 0.68f),   // [22] ButtonHovered
			ImVec4(0.8f, 0.5f, 0.5f, 1.0f),      // [23] ButtonActive
			ImVec4(0.3f, 0.69f, 1.0f, 0.53f),    // [24] Header
			ImVec4(0.44f, 0.61f, 0.86f, 1.0f),   // [25] HeaderHovered
			ImVec4(0.38f, 0.62f, 0.83f, 1.0f),   // [26] HeaderActive
			ImVec4(0.5f, 0.5f, 0.5f, 1.0f),      // [27] Separator
			ImVec4(0.7f, 0.6f, 0.6f, 1.0f),      // [28] SeparatorHovered
			ImVec4(0.9f, 0.7f, 0.7f, 1.0f),      // [29] SeparatorActive
			ImVec4(1.0f, 1.0f, 1.0f, 0.85f),     // [30] ResizeGrip
			ImVec4(1.0f, 1.0f, 1.0f, 0.6f),      // [31] ResizeGripHovered
			ImVec4(1.0f, 1.0f, 1.0f, 0.9f),      // [32] ResizeGripActive
			ImVec4(0.9f, 0.9f, 0.9f, 1.0f),      // [33] InputTextCursor        (new in 1.92)
			ImVec4(0.0f, 0.46f, 1.0f, 0.8f),     // [34] TabHovered
			ImVec4(0.4f, 0.52f, 0.67f, 0.84f),   // [35] Tab
			ImVec4(0.2f, 0.41f, 0.68f, 1.0f),    // [36] TabSelected
			ImVec4(0.38f, 0.62f, 0.83f, 1.0f),   // [37] TabSelectedOverline     (new in 1.91)
			ImVec4(0.07f, 0.1f, 0.15f, 0.97f),   // [38] TabDimmed
			ImVec4(0.13f, 0.26f, 0.42f, 1.0f),   // [39] TabDimmedSelected
			ImVec4(0.5f, 0.5f, 0.5f, 0.0f),      // [40] TabDimmedSelectedOverline (new in 1.91)
			ImVec4(0.7f, 0.6f, 0.6f, 0.5f),      // [41] DockingPreview
			ImVec4(0.0f, 0.0f, 0.0f, 0.0f),      // [42] DockingEmptyBg
			ImVec4(1.0f, 1.0f, 1.0f, 1.0f),      // [43] PlotLines
			ImVec4(0.0f, 0.87f, 1.0f, 1.0f),     // [44] PlotLinesHovered
			ImVec4(0.22f, 0.26f, 0.7f, 1.0f),    // [45] PlotHistogram
			ImVec4(0.8f, 0.26f, 0.26f, 1.0f),    // [46] PlotHistogramHovered
			ImVec4(0.48f, 0.72f, 0.89f, 0.49f),  // [47] TableHeaderBg
			ImVec4(0.3f, 0.3f, 0.35f, 1.0f),     // [48] TableBorderStrong
			ImVec4(0.23f, 0.23f, 0.25f, 1.0f),   // [49] TableBorderLight
			ImVec4(0.0f, 0.0f, 0.0f, 0.0f),      // [50] TableRowBg              (transparent)
			ImVec4(1.0f, 1.0f, 1.0f, 0.06f),     // [51] TableRowBgAlt           (subtle tint)
			ImVec4(0.38f, 0.62f, 0.83f, 1.0f),   // [52] TextLink                (new in 1.92)
			ImVec4(0.0f, 0.0f, 1.0f, 0.35f),     // [53] TextSelectedBg
			ImVec4(0.7f, 0.7f, 0.7f, 0.65f),     // [54] TreeLines               (new in 1.92)
			ImVec4(0.8f, 0.5f, 0.5f, 1.0f),      // [55] DragDropTarget
			ImVec4(0.0f, 0.0f, 0.0f, 0.0f),      // [56] DragDropTargetBg        (new in 1.92)
			ImVec4(1.0f, 1.0f, 1.0f, 1.0f),      // [57] UnsavedMarker           (new in 1.92)
			ImVec4(0.44f, 0.61f, 0.86f, 1.0f),   // [58] NavCursor
			ImVec4(0.3f, 0.3f, 0.3f, 0.56f),     // [59] NavWindowingHighlight
			ImVec4(0.2f, 0.2f, 0.2f, 0.35f),     // [60] NavWindowingDimBg
			ImVec4(0.2f, 0.2f, 0.2f, 0.35f),     // [61] ModalWindowDimBg
		};
	};

	/** @brief Gets the built-in default font role settings for the given role */
	static const ThemeSettings::FontRoleSettings& GetDefaultFontRole(FontRole role);

	// Named-map palette serialization (resilient to ImGui enum changes)
	static void PaletteToJson(json& themeJson, const std::array<ImVec4, ImGuiCol_COUNT>& palette);
	/** @brief Deserializes palette from named color map or legacy positional array */
	static void PaletteFromJson(const json& themeJson, std::array<ImVec4, ImGuiCol_COUNT>& palette);
	/**
	 * @brief Reads a theme file's "Theme" object into theme settings, palette included, without applying it. Also
	 * migrates old font and cursor settings and replaces a missing Body font with the default.
	 * @throws nlohmann::json::exception when the object does not fit.
	 */
	static void ThemeFromJson(const json& themeJson, ThemeSettings& theme);
	/** @brief Writes theme settings as a theme file's "Theme" object. */
	static json ThemeToJson(const ThemeSettings& theme);

	/** @brief Serializes cursor settings to JSON using named cursor type keys */
	static void CursorToJson(json& cursorJson, const ThemeSettings::CursorSettings& cursorSettings);
	/** @brief Deserializes cursor settings from named-key or legacy sparse-array format */
	static void CursorFromJson(const json& cursorJson, ThemeSettings::CursorSettings& cursor);

	/** @brief Order of the feature list in the left menu column. */
	enum class FeatureSortMode : std::uint8_t
	{
		Category = 0,  // Grouped under collapsible category headers
		Alphabetical   // Flat A-Z list
	};

	struct Settings
	{
		std::vector<InputCombo> ToggleKey = { InputCombo::Keyboard(VK_END) };
		std::vector<InputCombo> SkipCompilationKey = { InputCombo::Keyboard(VK_ESCAPE) };
		std::vector<InputCombo> EffectToggleKey = { InputCombo::Keyboard(VK_MULTIPLY) };                                     // toggle all effects
		std::vector<InputCombo> OverlayToggleKey = { InputCombo::Keyboard(VK_F10) };                                         // Global overlay toggle key for all overlays
		std::vector<InputCombo> ShaderBlockPrevKey = { InputCombo::Keyboard(VK_PRIOR) };                                     // Debug: cycle backward through shaders (PageUp)
		std::vector<InputCombo> ShaderBlockNextKey = { InputCombo::Keyboard(VK_NEXT) };                                      // Debug: cycle forward through shaders (PageDown)
		std::vector<InputCombo> CSEditorToggleKey = { InputCombo::Keyboard(VK_SHIFT), InputCombo::Keyboard(VK_END) };        // CS Editor toggle key
		std::vector<InputCombo> ScreenshotKey = { InputCombo::Keyboard(VK_SNAPSHOT) };                                       // Screenshot capture key
		std::vector<InputCombo> Effects11ToggleKey = { InputCombo::Keyboard(VK_SHIFT), InputCombo::Keyboard(VK_MULTIPLY) };  // Effects 11 toggle key
		std::vector<InputCombo> Effects11EditorKey = { InputCombo::Keyboard(VK_CONTROL), InputCombo::Keyboard(VK_END) };
		bool EnableShaderBlocking = false;               // Enable shader blocking hotkeys for debugging
		bool FirstTimeSetupCompleted = false;            // Track if first-time setup has been completed
		bool SkipClearCacheConfirmation = false;         // Skip confirmation dialog when clearing shader cache
		bool ShowPerformanceOverlay = false;             // Performance overlay window shown
		bool SmartClearShaderCacheDefault = false;       // Plain-click clears only active shaders instead of the full cache; Shift-click inverts
		bool BackgroundShaderCompilationOnBoot = false;  // Load the menu immediately and compile shaders in the background on boot (same as the Skip Compilation key)
		bool HideCompilationHUDInVR = false;             // VR immersion: suppress the background-compilation progress HUD (the blocking/foreground compile warning still shows)
		FeatureSortMode FeatureListSort = FeatureSortMode::Category;
		bool AutoHideFeatureList = false;    // Auto-hide left feature list panel, show on hover
		bool SkipConstraintWarning = false;  // Skip popup when a setting change creates new constraints
		bool RequireShiftToDock = true;      // Require holding Shift to dock windows
		bool UseResolutionFont = true;       // When true, runtime font size scales with screen resolution; when persisted to theme files, FontSize is zeroed for backward compatibility
		float AnimationSpeed = 1.0f;         // Menu animation speed multiplier (Util::Anim::Speed clamps it to the supported range)
		bool ReduceUIAnimations = false;     // Snap menu animations (hover fades, slides, expanding search) instead of easing
		bool ShowSettingInformation = true;
		std::uint32_t FeatureListFilter = 0;  // Feature list filters (FeatureListFilter bits); read in Load, unknown bits dropped
		ThemeSettings Theme;
		std::string SelectedThemePreset = "";     // Currently selected theme preset (empty = custom/user theme)
		std::string LastSettingsSection;          // Settings page section shown last (SettingsSectionIds); unknown = first section
		std::vector<std::string> RecentFeatures;  // Short names of the features opened last, newest first, at most MAX_RECENT_FEATURES
	};
	/** @brief Cap on Settings::RecentFeatures, the recently opened features Home lists. */
	static constexpr size_t MAX_RECENT_FEATURES = 6;
	/** @brief Gets the current theme settings */
	const ThemeSettings& GetTheme() const { return settings.Theme; }

	/** @brief Feature title scale from the theme, defaulted when malformed and clamped to the UI slider range. */
	float GetFeatureTitleScale() const
	{
		float scale = settings.Theme.FeatureHeading.FeatureTitleScale;
		if (!std::isfinite(scale))
			scale = ThemeManager::Constants::DEFAULT_FEATURE_TITLE_SCALE;
		return std::clamp(scale, ThemeManager::Constants::SETTINGS_TITLE_SCALE_MIN, ThemeManager::Constants::SETTINGS_TITLE_SCALE_MAX);
	}
	/** @brief Gets the mutable menu settings */
	Settings& GetSettings() { return settings; }
	/** @brief Gets the menu settings */
	const Settings& GetSettings() const { return settings; }
	/** @brief Gets the DXGI adapter for GPU memory queries */
	winrt::com_ptr<IDXGIAdapter3> GetDXGIAdapter3() const { return dxgiAdapter3; }
	/** @brief Gets the mutable font role settings for the given role */
	ThemeSettings::FontRoleSettings& GetFontRoleSettings(FontRole role) { return settings.Theme.FontRoles[static_cast<size_t>(role)]; }
	/** @brief Gets the font role settings for the given role */
	const ThemeSettings::FontRoleSettings& GetFontRoleSettings(FontRole role) const { return settings.Theme.FontRoles[static_cast<size_t>(role)]; }
	/** @brief Gets the loaded ImFont pointer for the given role */
	ImFont* GetFont(FontRole role) const { return MenuFonts::GetAtlasState().GetFont(static_cast<size_t>(role)); }
	/** @brief Texture icons loaded by IconLoader (save/load/logo/categories/â€¦). */
	Util::IconLoader::UIIcons& GetUIIcons() { return Util::IconLoader::GetIcons(); }
	const Util::IconLoader::UIIcons& GetUIIcons() const { return Util::IconLoader::GetIcons(); }

	/** @brief Queues a feature (by GetShortName()) or built-in page (by canonicalId, e.g.
	 *  "Performance") to be selected in the left panel on the next frame.
	 *  @param sectionAnchor Optional: an anchor id a feature's own DrawSettings can
	 *  check (via pendingSectionAnchor) to scroll to a specific heading once selected,
	 *  instead of leaving the panel at whatever scroll position it was last left at. */
	/** @brief Opens Scene Manager in its standalone menu page. */
	void OpenSceneManager();
	/** @brief Opens a feature page after closing any editor tool safely. */
	void OpenFeaturePage(const std::string& featureName);
	void SelectFeatureMenu(const std::string& featureName, const std::string& sectionAnchor = "");

	/** @brief Returns true and clears the pending section anchor if it matches @p anchor;
	 *  a feature's own DrawSettings calls this to consume a hub subsection link's scroll
	 *  target (see SelectFeatureMenu) exactly once, without exposing the raw field. */
	bool ConsumeSectionAnchor(const std::string& anchor)
	{
		if (pendingSectionAnchor != anchor)
			return false;
		pendingSectionAnchor.clear();
		return true;
	}

	/** @brief Active keyboard shortcuts for the main menu. */
	const std::vector<MenuShortcuts::Shortcut>& GetShortcuts() const { return shortcuts; }
	/** @brief The page selected in the standalone menu. */
	std::string_view GetSelectedMenuId() const { return selectedMenuId; }

	/** @brief Session-only show state of overlay windows, set by the overlay toggle. */
	bool overlayVisible = false;

public:
	// Move KeyEvent struct here
	class CharEvent : public RE::InputEvent
	{
	public:
		uint32_t keyCode;  // 18 (ascii code)
	};
	struct KeyEvent
	{
		explicit KeyEvent(const RE::ButtonEvent* a_event) :
			keyCode(a_event->GetIDCode()),
			device(a_event->GetDevice()),
			eventType(a_event->GetEventType()),
			value(a_event->Value()),
			heldDownSecs(a_event->HeldDuration()),
			thumbstickX(0.0f),
			thumbstickY(0.0f) {}

		explicit KeyEvent(const CharEvent* a_event) :
			keyCode(a_event->keyCode),
			device(a_event->GetDevice()),
			eventType(a_event->GetEventType()),
			value(0),
			heldDownSecs(0),
			thumbstickX(0.0f),
			thumbstickY(0.0f) {}

		explicit KeyEvent(const RE::ThumbstickEvent* a_event) :
			keyCode(0),  // For thumbstick events, keyCode/value are replaced by x/y floats
			device(a_event->GetDevice()),
			eventType(a_event->GetEventType()),
			value(0),
			heldDownSecs(0),
			thumbstickX(a_event->xValue),
			thumbstickY(a_event->yValue)
		{}
		// For thumbstick events, keyCode/value are replaced by x/y floats
		uint32_t keyCode;
		RE::INPUT_DEVICE device;
		RE::INPUT_EVENT_TYPE eventType;
		float value = 0;
		float heldDownSecs = 0;
		float thumbstickX = 0.0f;
		float thumbstickY = 0.0f;
		[[nodiscard]] constexpr bool IsPressed() const noexcept { return value > 0.0F; }
		[[nodiscard]] constexpr bool IsRepeating() const noexcept { return heldDownSecs > 0.0F; }
		[[nodiscard]] constexpr bool IsDown() const noexcept { return IsPressed() && (heldDownSecs == 0.0F); }
	};
	// VR overlay input and cursor helpers
	void ProcessVROverlayInput();

private:
	Settings settings;
	bool backgroundVisible = true;

	/** @brief One persisted hotkey; every hotkey list in the menu is derived from these rows. */
	struct HotkeyBinding
	{
		const char* key;                                              ///< Settings name, also the id features bind to.
		std::vector<InputCombo> Settings::* member;                   ///< Stored binding.
		bool Menu::* capturing;                                       ///< True while the settings UI records a new binding.
		void (Menu::*action)() = nullptr;                             ///< Built-in action; null when a feature binds one.
		const char* legacyKey = nullptr;                              ///< Older settings name still read on load.
		std::vector<InputCombo> Settings::* previewMember = nullptr;  ///< Binding used instead while the CS Editor previews.
		bool swallowInImGui = true;                                   ///< Hide the key from ImGui while the menu has focus.
		bool consumesEscape = false;                                  ///< Firing it skips the Escape close handling.
	};
	/** @brief Rows in dispatch order: the first row whose binding matches a key wins. */
	static std::span<const HotkeyBinding> HotkeyBindings();
	/** @return Whether a built-in or bound action ran. */
	bool RunHotkeyAction(const HotkeyBinding& a_binding);
	void ToggleEditorFromHotkey();
	void ToggleMenuFromHotkey();
	void SkipCompilationFromHotkey();
	void ToggleEffectsFromHotkey();
	void PreviousShaderBlockFromHotkey();
	void NextShaderBlockFromHotkey();
	void ToggleOverlayFromHotkey();
	std::mutex hotkeyHandlersMutex;
	std::map<std::string, std::function<void()>, std::less<>> hotkeyHandlers;

	std::string cachedIniPath;  // io.IniFilename must point to a string that lives for the duration of the runtime

	// Menu navigation
	SidebarState sidebar;
	SidebarState editorSidebar;
	std::string selectedMenuId = "Home";
	std::string editorSelectedMenuId = "Home";
	std::map<std::string, bool> categoryExpansionStates;
	std::string pendingFeatureSelection;  // Feature to select on next frame
	// Anchor id set alongside pendingFeatureSelection (see SelectFeatureMenu); a
	// feature's DrawSettings consumes it via ConsumeSectionAnchor to scroll there.
	std::string pendingSectionAnchor;
	int pendingFeatureStep = 0;       // Ctrl+PgUp / Ctrl+PgDn request, applied by the feature list this frame
	Feature* shownFeature = nullptr;  // Feature whose page the right column drew; read by shortcuts the frame after

	// Keyboard shortcuts, built on the first DrawSettings and dispatched once per frame
	std::vector<MenuShortcuts::Shortcut> shortcuts;

	// Undo / redo of feature settings edited in this menu; a separate history from the CS Editor's
	enum class UndoRequest : std::uint8_t
	{
		None,
		Undo,
		Redo
	};
	UndoHistory undoHistory;
	bool backgroundPeekActive = false;
	UndoRequest pendingUndo = UndoRequest::None;  // Set by Ctrl+Z / Ctrl+Y, applied at the start of the next DrawSettings

	// Input event handling
	std::vector<KeyEvent> _keyEventQueue;
	mutable std::shared_mutex _inputEventMutex;
	std::atomic<int64_t> _directInputWheelDelta = 0;

	// Keys whose key-down already fired a combo hotkey. Their matching key-up is
	// suppressed so a shared single-key binding (e.g. End) doesn't also fire once
	// the modifier is released first.
	std::unordered_set<uint32_t> _comboFiredKeys;

	// Escape closes the menu or editor on key-up in ProcessInputEventQueue, which runs before
	// ImGui::NewFrame. The key-down reached ImGui through an earlier frame's queue, so widgets see
	// IsKeyPressed(Escape) and call ConsumeEscape() at least one frame before the release is
	// handled; the claim waits here until that release reads it with TakeConsumedEscape().
	bool escapeConsumed = false;

	// Settings page: Disable at Boot list filter
	std::string disableAtBootSearch;
	bool disableAtBootDisabledOnly = false;

	// Skyrim AFK vanity camera: delayed spin while idle. Held off while any CS UI is open.
	bool vanityCameraDisabled = false;
	float savedVanityCameraDelay = 180.0f;

	/// Changed only through Open() and Close(), so a close always saves.

	Menu() = default;

	/**
	 * @brief Draws the Settings page.
	 * @param navigation Draws only the section list instead of the selected section.
	 */
	void DrawSettingsPage(bool navigation = false);
	void DrawDisableAtBootSettings();
	/** @brief Applies a queued undo or redo before anything draws, and reports it with a toast. */
	void ApplyPendingUndo();
	/** @brief Moves a feature to the front of Settings::RecentFeatures, dropping the oldest past the cap. */
	void RecordRecentFeature(const std::string& shortName);
	/** @brief Binds the shortcut table's actions to this menu's state. */
	MenuShortcuts::Actions MakeShortcutActions();
	/** @brief Runs pressed shortcuts unless typing, capturing a hotkey, a modal or the CS Editor should have the keys. */
	void DispatchShortcuts();

	void addToEventQueue(KeyEvent e);
	void ProcessInputEventQueue();
	bool IsCapturingHotkeyInput() const;
	winrt::com_ptr<IDXGIAdapter3> dxgiAdapter3;
};
