#include "NativeSession.h"

#ifdef OS_NATIVE_RENDERER
#	include "NativeBundle.h"
#	include "NativeRuntime.h"
#	include "NativeMaterialIndex.h"
#	include <thread>
#	include "NativeLightPublication.h"
#	include "Utils/FileSystem.h"

#	include <algorithm>
#	include <atomic>
#	include <filesystem>
#	include <cwchar>
#	include <fstream>
#	include <nlohmann/json.hpp>
#	include <stdexcept>
#	include <string>

namespace OSNative
{
	namespace
	{
		std::atomic_bool pending{}, failed{}, available{}, started{}, menuReady{};
		std::atomic<HWND> hostWindow{}, outputWindow{};
		std::atomic<ULONGLONG> lastDisplay{};
		const RuntimeAPI* runtimeAPI{};

		void Presented(void* host, void* output) noexcept
		{
			lastDisplay.store(0, std::memory_order_release);
			hostWindow.store(static_cast<HWND>(host), std::memory_order_relaxed);
			outputWindow.store(static_cast<HWND>(output), std::memory_order_relaxed);
			if (host && output)
				lastDisplay.store(GetTickCount64(), std::memory_order_release);
		}

		void AssetsReady() noexcept
		{
			EnableTextureLoading();
			menuReady.store(true, std::memory_order_release);
		}

		void StartupStage(const char* stage) noexcept
		{
			logger::info("[Native Renderer] {}", stage);
		}

		void Retire() noexcept
		{
			available.store(false, std::memory_order_release);
			Presented(nullptr, nullptr);
		}

		std::filesystem::path RequestFile()
		{
			return Util::PathHelpers::GetCommunityShaderPath() / L"NativeRenderer.next";
		}

		std::filesystem::path Viewer()
		{
			const auto plugin = Util::PathHelpers::GetCurrentModuleRealPath();
			if (plugin.empty() || !plugin.is_absolute())
				return {};
			return plugin.parent_path() / L"CommunityShaders" / L"Native" / kBundle / L"OpenShadersNative.dll";
		}

		bool Ready()
		{
			using Util::PathHelpers::SafeExists;
			const auto viewer = Viewer();
			if (viewer.empty() || !SafeExists(viewer)) {
				logger::error("[Native Renderer] Missing paired DX12 module. Install the complete native AIO.");
				return false;
			}
			const auto plugins = Util::PathHelpers::GetCommunityShaderPath().parent_path();
			if (SafeExists(plugins / L"SkyrimDX12Observer.dll") || GetModuleHandleW(L"SkyrimDX12Observer.dll")) {
				logger::error("[Native Renderer] Disable SkyrimDX12Observer.dll. The native plugin includes its own observer.");
				return false;
			}
			const auto shaders = viewer.parent_path() / L"shaders";
			for (const auto* name : kPrograms) {
				const auto path = shaders / name;
				std::error_code ec;
				if (!std::filesystem::file_size(path, ec) || ec) {
					logger::error("[Native Renderer] Missing or empty shader {}", Util::PathHelpers::ToUtf8(path));
					return false;
				}
			}
			return true;
		}

		// Read only the optional startup seed, before any observer tasks run.
		// Direct replacement preserves separate emitters even when a legacy
		// profile contains nonzero grouping and exclusion radii.
		DX12Native::NativeLightSettings LightSettings() noexcept
		{
			using Json = nlohmann::json;
			constexpr DX12Native::NativeLightSettings separate{ 0, 0 };
			try {
				const auto path = Util::PathHelpers::GetSettingsUserPath();
				if (path.empty() || !std::filesystem::is_regular_file(path))
					return separate;
				std::ifstream file(path, std::ios::binary | std::ios::ate);
				const std::streamoff bytes = file.tellg();
				if (bytes <= 0 || bytes > 4 * 1024 * 1024)
					return separate;
				std::string text(static_cast<std::size_t>(bytes), '\0');
				file.seekg(0);
				if (!file.read(text.data(), static_cast<std::streamsize>(bytes)) ||
				    file.peek() != std::char_traits<char>::eof() || file.bad() || text.find('\0') != std::string::npos)
					return separate;
				const auto limitDepth = [](int depth, Json::parse_event_t, Json&) {
					if (depth > 64)
						throw std::length_error("DX12 settings nested too deeply");
					return true;
				};
				const auto root = Json::parse(text, limitDepth, false);
				const auto member = [](const Json& object, const char* name) -> const Json& {
					static const Json missing = nullptr;
					const auto it = object.find(name);
					return it == object.end() ? missing : *it;
				};
				if (root.is_discarded())
					return separate;
				const auto& dx12 = member(root, "DX12");
				const auto& direct = member(member(dx12, "RaytracedIllumination"), "direct");
				const auto& enabled = member(direct, "enabled");
				if (!enabled.is_boolean() || enabled.get<bool>())
					return separate;

				const auto& scene = member(dx12, "NativeScene");
				const auto radius = [&](const char* name, uint32_t fallback) {
					const auto& value = member(scene, name);
					if (!value.is_number_integer())
						return fallback;
					const auto bounded = std::clamp(value.get<double>(), 0.0, double(DX12Native::kFullShadowRadiusMax));
					return DX12Native::SanitizeFullShadowRadius(static_cast<uint32_t>(bounded));
				};
				return { radius("RuntimeUnificationRadius", DX12Native::kDefaultRuntimeUnificationRadius),
					radius("PreparedExclusionRadius", DX12Native::kDefaultPreparedExclusionRadius) };
			} catch (const std::exception&) {
				return separate;
			}
		}

		bool LoadRenderer()
		{
			const auto file = Viewer();
			const auto module = LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!module) {
				const auto error = GetLastError();
				logger::error("[Native Renderer] DX12 module load failed ({})", error);
				return false;
			}
			const auto query = reinterpret_cast<QueryRuntime>(GetProcAddress(module, "OpenShadersNativeRuntime"));
			const auto* api = query ? query() : nullptr;
			if (!api || api->size != sizeof(RuntimeAPI) || api->configSize != sizeof(RuntimeConfig) ||
			    !api->bundle || std::wcscmp(api->bundle, kBundle) != 0 || !api->run || !api->supplyMenu) {
				logger::error("[Native Renderer] AIO module and plugin are from different builds");
				FreeLibrary(module);
				return false;
			}
			// The renderer owns WndProcs, device callbacks and worker code for
			// this session. Keep its loader reference until process teardown.
			runtimeAPI = api;
			return true;
		}

		bool StartObserver()
		{
			const auto settings = LightSettings();
			ConfigureNativeLights(settings.unify, settings.exclude);
			available.store(true, std::memory_order_release);
			if (RegisterObserver())
				return true;
			Retire();
			return false;
		}

		bool ClearRequest()
		{
			std::error_code ec;
			std::filesystem::remove(RequestFile(), ec);
			if (ec)
				logger::error("[Native Renderer] Cannot clear next launch request: {}", ec.message());
			return !ec;
		}
	}

	bool Pending() noexcept { return pending.load(); }
	bool QueueFailed() noexcept { return failed.load(); }

	bool Queue(bool enable)
	{
		const bool ok = enable ?
		                    Ready() && Util::FileHelpers::WriteFileAtomically(RequestFile(), "native\n", "native renderer request") :
		                    !Pending() || ClearRequest();
		if (ok)
			pending.store(enable);
		failed.store(!ok);
		return ok;
	}

	bool TryStart()
	{
		wchar_t overrideMode[2]{};
		const bool specified = GetEnvironmentVariableW(L"OPENSHADERS_NATIVE", overrideMode, 2) == 1;
		const bool queued = Util::PathHelpers::SafeExists(RequestFile());
		if (queued && !ClearRequest()) {
			pending.store(true);
			failed.store(true);
			return false;
		}
		if (specified ? overrideMode[0] != L'1' : !queued)
			return false;
		const auto runtime = REL::Module::get().version();
		if (runtime.major() != 1 || (runtime.minor() != 5 && runtime.minor() != 6) || !Ready() || !LoadRenderer() || !StartObserver()) {
			logger::error("[Native Renderer] Startup declined. Continuing with saved Open Shaders settings.");
			failed.store(true);
			return false;
		}
		logger::info("[Native Renderer] Observer owns this session. Open Shaders render hooks skipped.");
		return true;
	}

	bool AttachTextureHook(void** original, void* hook) noexcept
	{
		return stl::detour_attach(original, hook) == NO_ERROR;
	}

	bool RendererAvailable() noexcept
	{
		return available.load(std::memory_order_acquire);
	}

	bool OwnsPresentation(void* host) noexcept
	{
		const auto stamp = lastDisplay.load(std::memory_order_acquire);
		if (!RendererAvailable() || !stamp || GetTickCount64() - stamp > 180)
			return false;
		const auto output = outputWindow.load(std::memory_order_relaxed);
		return host && hostWindow.load(std::memory_order_relaxed) == host && GetForegroundWindow() == host &&
		       output && IsWindowVisible(output) && !IsIconic(output) && lastDisplay.load(std::memory_order_acquire) == stamp;
	}

	bool SupplyMenu(void* swap, void* context, void* host) noexcept
	{
		return RendererAvailable() && menuReady.load(std::memory_order_acquire) && runtimeAPI->supplyMenu(swap, context, host);
	}

	void StartViewer() noexcept
	{
		if (!RendererAvailable() || !runtimeAPI || started.exchange(true))
			return;
		try {
			const auto settings = Util::PathHelpers::GetSettingsUserPath();
			// This work owns a message queue, COM apartment, GPU queue and
			// swap chain for the session. Never occupy a shared pool thread.
			std::thread([settings] {
				try {
					SetThreadDescription(GetCurrentThread(), L"Open Shaders DX12");
					std::wstring path(32768, L'\0');
					const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
					if (!length || length >= path.size())
						throw std::runtime_error("Cannot resolve Skyrim Data directory");
					path.resize(length);
					const auto root = std::filesystem::path(path).parent_path() / L"Data";
					DEVMODEW mode{};
					mode.dmSize = static_cast<WORD>(sizeof(mode));
					const bool display = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) != FALSE;
					wchar_t fg[2]{};
					const bool generate = GetEnvironmentVariableW(L"OPENSHADERS_NATIVE_FG", fg, 2) == 1 && fg[0] == L'1';
					const RuntimeConfig config{
						static_cast<std::uint32_t>(display ? std::clamp(mode.dmPelsWidth, 640UL, 7680UL) : 1280UL),
						static_cast<std::uint32_t>(display ? std::clamp(mode.dmPelsHeight, 360UL, 4320UL) : 720UL),
						generate ? 1u : 0u, settings.c_str(), root.c_str(),
						TextureAt, RecordNativeTexture, EarlyTextures() ? IndexNativeTexture : nullptr,
						AssetsReady, PluginAt, ReadAsset,
						Presented, Retire, StartupStage
					};
					logger::info("[Native Renderer] Starting in-process DX12 worker on thread {}", GetCurrentThreadId());
					const int result = runtimeAPI->run(config);
					Retire();
					if (result)
						logger::error("[Native Renderer] DX12 worker stopped ({}). Restored the Skyrim window.", result);
				} catch (const std::exception& e) {
					Retire();
					logger::error("[Native Renderer] DX12 worker failed: {}", e.what());
				} catch (...) {
					Retire();
				}
			}).detach();
		} catch (const std::exception& e) {
			Retire();
			logger::error("[Native Renderer] Worker launch failed: {}", e.what());
		}
	}
}
#endif
