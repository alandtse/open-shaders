#include "BuildInfo.h"
#include "Compatibility.h"
#include "Deferred.h"
#include "Features/DX12/NativeSession.h"
#include "Features/Upscaling.h"
#include "FrameAnnotations.h"
#include "Globals.h"
#include "Hooks.h"
#include "I18n/I18n.h"
#include "Integrity.h"
#include "Menu.h"
#include "Menu/AdvancedSettingsRenderer.h"
#include "Menu/ThemeManager.h"
#include "NativeMenu/NativeMenu.h"
#include "OSAPI/OSPluginApi.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/EditorIDCache.h"
#include "Utils/FileSystem.h"
#include "Utils/VersionGate.h"
#include "VRAPI/CSpluginapi.h"

#include <fstream>
#include <spdlog/sinks/ostream_sink.h>

std::list<std::string> errors;

bool Load();

void InitializeLog([[maybe_unused]] spdlog::level::level_enum a_level = spdlog::level::info)
{
#ifndef NDEBUG
	auto sink = std::make_shared<spdlog::sinks::msvc_sink_mt>();
#else
	const auto path = Util::PathHelpers::GetLogPath();
	if (path.empty()) {
		util::report_and_fail("Failed to find standard logging directory"sv);
	}

	// spdlog's file sink needs an ANSI name, which a Documents folder does not always have.
	Util::FileHelpers::EnsureDirectoryExists(path.parent_path());
	auto file = std::make_shared<std::ofstream>(path, std::ios::binary | std::ios::trunc);
	spdlog::sink_ptr sink(new spdlog::sinks::ostream_sink_mt(*file), [file](auto* a_sink) { delete a_sink; });
#endif

#ifndef NDEBUG
	const auto level = spdlog::level::trace;
#else
	const auto level = a_level;
#endif

	auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
	log->set_level(level);
	log->flush_on(spdlog::level::info);

	spdlog::set_default_logger(std::move(log));
	spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] [%t] [%s:%#] %v");
}

SKSE_PLUGIN_LOAD(const SKSE::LoadInterface* a_skse)
{
#ifndef NDEBUG
	while (!REX::W32::IsDebuggerPresent()) {};
#endif
	InitializeLog();
	logger::info("Loaded {} {}", Plugin::NAME, Plugin::VERSION.string());
	SKSE::Init(a_skse, { .log = false });
	if (Plugin::BUILD_DESCRIBE != std::format("v{}", Util::GetFormattedVersion(Plugin::VERSION)))
		logger::info("Build {}", Util::GetBuildLabel());
	SKSE::AllocTrampoline(1 << 12);
#ifdef OS_NATIVE_RENDERER
	if (!REL::Module::IsVR() && OSNative::TryStart())
		return true;
#endif
	return Load();
}

SKSE_PLUGIN_VERSION = []() noexcept {
	SKSE::PluginVersionData v;
	v.PluginName(Plugin::NAME.data());
	v.PluginVersion(Plugin::VERSION);
	v.UsesAddressLibrary();
	v.UsesNoStructs();
	return v;
}();

SKSE_PLUGIN_QUERY(const SKSE::QueryInterface*, SKSE::PluginInfo* pluginInfo)
{
	pluginInfo->name = SKSEPlugin_Version.pluginName;
	pluginInfo->infoVersion = SKSE::PluginInfo::kVersion;
	pluginInfo->version = SKSEPlugin_Version.pluginVersion;
	return true;
}

// SKSE keeps one listener per plugin handle, so CSAP and OSAP share this callback.
void PluginApiMessageHandler(SKSE::MessagingInterface::Message* message)
{
	CSPluginAPI::ModMessageHandler(message);
	OSPluginAPI::ModMessageHandler(message);
}

void MessageHandler(SKSE::MessagingInterface::Message* message)
{
	switch (message->type) {
	case SKSE::MessagingInterface::kPostLoad:
		{
			// Null sender: consumer plugins dispatch the interface request to us by name.
			auto messaging = SKSE::GetMessagingInterface();
			if (!messaging || !messaging->RegisterListener(nullptr, PluginApiMessageHandler))
				logger::error("Failed to register Community Shaders API message listener");
			else
				logger::debug("Registered Community Shaders API message listener during PostLoad");

			break;
		}
	case SKSE::MessagingInterface::kPreLoadGame:
	case SKSE::MessagingInterface::kNewGame:
		{
			AdvancedSettingsRenderer::ResetDevelopmentConditionsState();
			if (errors.empty())
				Feature::ForEachLoadedFeature("GameReset", [](Feature* feature) { feature->GameReset(); });
			break;
		}
	case SKSE::MessagingInterface::kPostPostLoad:
		{
			if (errors.empty()) {
				Deferred::Hooks::Install();
				Hooks::Install();
				Util::EditorIDCache::Install();
				EngineFix::InstallOnPostPostLoadFixes();
				FrameAnnotations::OnPostPostLoad();

				globals::state->flatWorldMapLoaded = GetModuleHandleW(L"FlatMapMarkersSSE.dll") != nullptr;
				if (globals::state->flatWorldMapLoaded)
					logger::info("FlatMapMarkersSSE detected, treating the world map as flat art");

				auto shaderCache = globals::shaderCache;

				globals::menu->RegisterPluginActions();
				for (auto* feature : Feature::GetFeatureList())
					feature->RegisterUxActions();

				// Run feature PostPostLoad() first so features can disable themselves if needed
				Feature::ForEachLoadedFeature("PostPostLoad", [](Feature* feature) { feature->PostPostLoad(); });

				// Now validate disk cache after features have had a chance to modify their state
				shaderCache->ValidateDiskCache();

				if (shaderCache->UseFileWatcher())
					shaderCache->StartFileWatcher();
			}

			break;
		}
	case SKSE::MessagingInterface::kDataLoaded:
		{
			for (auto it = errors.begin(); it != errors.end(); ++it) {
				auto& errorMessage = *it;
				RE::DebugMessageBox(std::format("{}\n{}\nAll hooks and features are disabled.", Plugin::DISPLAY_NAME, errorMessage).c_str());
			}

			if (errors.empty()) {
				globals::OnDataLoaded();
				State::RegisterSceneTransitions();
				UnifiedPresetCatalog::GetSingleton().ShowStartupConflicts();
				EngineFix::InstallOnDataLoadedFixes();
				FrameAnnotations::OnDataLoaded();

				auto shaderCache = globals::shaderCache;
				shaderCache->menuLoaded = true;

				while (shaderCache->IsCompiling() && !shaderCache->backgroundCompilation && !globals::game::quitGame) {
					std::this_thread::sleep_for(100ms);
				}

				if (globals::game::quitGame) {
					logger::info("Game was closed, skipping feature DataLoaded methods");
					break;
				}

				if (shaderCache->HasFeatureSetChanges()) {
					shaderCache->CommitFeatureSetChange();
				} else if (shaderCache->IsDiskCacheActive()) {
					shaderCache->WriteDiskCacheInfo();
				}

				Feature::ForEachLoadedFeature("DataLoaded", [](Feature* feature) { feature->DataLoaded(); });
				globals::state->startupMenuInitializationComplete.store(true, std::memory_order_release);

				NativeMenu::Register();
			}

			break;
		}
	case SKSE::MessagingInterface::kSaveGame:
		Util::EnvironmentControls::ReleaseTimeForSave();
		break;
	case SKSE::MessagingInterface::kPostLoadGame:
		{
			AdvancedSettingsRenderer::ResetDevelopmentConditionsState();
			if (errors.empty())
				Feature::ForEachLoadedFeature("GameLoaded", [](Feature* feature) { feature->GameLoaded(); });
			break;
		}
	}
}

bool Load()
{
	if (REL::Module::IsVR()) {  // Pre-ReInit check; globals::game::isVR not populated yet
		REL::IDDB::get().IsVRAddressLibraryAtLeastVersion("0.311.0", true);
	}

	auto privateProfileRedirectorVersion = Util::GetDllVersion(L"Data/SKSE/Plugins/PrivateProfileRedirector.dll");
	if (privateProfileRedirectorVersion.has_value() && privateProfileRedirectorVersion.value().compare(REL::Version(0, 6, 2)) == std::strong_ordering::less) {
		stl::report_and_fail("Old version of PrivateProfileRedirector detected, 0.6.2+ required if using it."sv);
	}

	// Frame generation is flatrim-only; the DRS reset must precede any D3D device.
	if (!REL::Module::IsVR()) {
		Streamline::EnsureDriverProfileAllowsDLSSG();

		if (Streamline::IsSmoothMotionEnabledForProfile())
			logger::warn(
				"NVIDIA Smooth Motion is enabled for this profile. It is known to crash "
				"alongside D3D11 hooking mods (including this plugin). Disable Smooth "
				"Motion for Skyrim Special Edition in the NVIDIA App if you experience "
				"crashes at startup.");
	}

	auto messaging = SKSE::GetMessagingInterface();
	messaging->RegisterListener("SKSE", MessageHandler);

	globals::OnInit();
	globals::ReInit();

	auto state = globals::state;

	// Initialize i18n system (loads English fallback and discovers available locales)
	I18n::GetSingleton()->Init();

	state->Load();
	state->LoadTheme();  // Load the active theme preset

	// Initialize theme system - create default themes and discover existing ones
	globals::menu->CreateDefaultThemes();  // Creates JSON files if they don't exist
	auto themeManager = ThemeManager::GetSingleton();
	themeManager->DiscoverThemes();  // Discover all available themes

	auto log = spdlog::default_logger();
	log->set_level(state->GetLogLevel());

	Integrity::Start();

	for (const auto& plugin : Compatibility::GetIncompatiblePlugins()) {
		if (std::filesystem::exists(plugin.dll)) {
			auto dllName = stl::utf16_to_utf8(plugin.dll).value_or("<unicode conversion error>"s);
			auto errorMessage = plugin.reason.empty() ?
			                        std::format("Incompatible DLL {} detected. Remove it to use {}.", dllName, Plugin::DISPLAY_NAME) :
			                        std::format("Incompatible DLL {} detected ({}). Remove it to use {}.", dllName, plugin.reason, Plugin::DISPLAY_NAME);
			logger::error("{}", errorMessage);
			errors.push_back(errorMessage);
		}
	}

	for (const auto& plugin : Compatibility::GetOutdatedPlugins()) {
		if (!std::filesystem::exists(plugin.dll))
			continue;
		const auto version = Util::GetDllVersion(plugin.dll);
		if (Util::IsBelowMinimum(version, plugin.minimumVersion, plugin.blockUnreadableVersion)) {
			auto dllName = stl::utf16_to_utf8(plugin.dll).value_or("<unicode conversion error>"s);
			const auto versionString = version ? version->string(".") : "<unknown>"s;
			auto errorMessage = plugin.reason.empty() ?
			                        std::format("Incompatible version {} of {} detected ({} or newer required). Update or remove it to use {}.", versionString, dllName, plugin.minimumVersion.string("."), Plugin::DISPLAY_NAME) :
			                        std::format("Incompatible version {} of {} detected ({} or newer required; {}). Update or remove it to use {}.", versionString, dllName, plugin.minimumVersion.string("."), plugin.reason, Plugin::DISPLAY_NAME);
			logger::error("{}", errorMessage);
			errors.push_back(errorMessage);
		}
	}

	auto pushMissingDllError = [&](std::string_view dllName) {
		auto errorMessage = std::format("Required DLL {} was missing. Install it to use {}.", dllName, Plugin::DISPLAY_NAME);
		logger::error("{}", errorMessage);
		errors.push_back(errorMessage);
	};

	// Engine Fixes: VR accepts either EngineFixesVR.dll or the EngineFixes.dll NG
	if (globals::game::isVR) {
		if (!LoadLibrary(L"Data/SKSE/Plugins/EngineFixesVR.dll") && !LoadLibrary(L"Data/SKSE/Plugins/EngineFixes.dll")) {
			pushMissingDllError("EngineFixesVR.dll or EngineFixes.dll");
		}
	} else {
		if (!LoadLibrary(L"Data/SKSE/Plugins/EngineFixes.dll")) {
			pushMissingDllError(stl::utf16_to_utf8(L"Data/SKSE/Plugins/EngineFixes.dll").value_or("<unicode conversion error>"s));
		}
	}

	// Empty RequiredDLLs array, if necessary we can add a dll here in the future without needing to modify the plugin loading logic.
	const std::array<LPCWSTR, 0> requiredDLLs{};

	for (const auto dll : requiredDLLs) {
		if (!LoadLibrary(dll)) {
			pushMissingDllError(stl::utf16_to_utf8(dll).value_or("<unicode conversion error>"s));
		}
	}

	if (errors.empty()) {
		Hooks::InstallEarlyHooks();
		logger::debug("Calling feature Load methods");
		Feature::ForEachLoadedFeature("Load", [](Feature* feature) { feature->Load(); });
	}

	return true;
}
