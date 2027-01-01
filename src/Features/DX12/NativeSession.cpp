#include "NativeSession.h"

#ifdef OS_NATIVE_RENDERER
#	include "NativeBundle.h"
#	include "NativeLightPublication.h"
#	include "Utils/FileSystem.h"

#	include <algorithm>
#	include <atomic>
#	include <filesystem>
#	include <format>
#	include <fstream>
#	include <nlohmann/json.hpp>
#	include <stdexcept>
#	include <string>

namespace OSNative
{
	namespace
	{
		std::atomic_bool pending{}, failed{};

		std::filesystem::path RequestFile()
		{
			return Util::PathHelpers::GetCommunityShaderPath() / L"NativeRenderer.next";
		}

		std::filesystem::path Viewer()
		{
			const auto plugin = Util::PathHelpers::GetCurrentModuleRealPath();
			if (plugin.empty() || !plugin.is_absolute())
				return {};
			return plugin.parent_path() / L"CommunityShaders" / L"Native" / kBundle / L"SkyrimDX12.exe";
		}

		bool Ready()
		{
			using Util::PathHelpers::SafeExists;
			const auto viewer = Viewer();
			if (viewer.empty() || !SafeExists(viewer)) {
				logger::error("[Native Renderer] Missing paired viewer. Install the complete native AIO.");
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

		bool StartObserver()
		{
			const auto settings = LightSettings();
			ConfigureNativeLights(settings.unify, settings.exclude);
			return RegisterObserver();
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
		if (runtime.major() != 1 || (runtime.minor() != 5 && runtime.minor() != 6) || !Ready() || !StartObserver()) {
			logger::error("[Native Renderer] Startup declined. Continuing with saved Open Shaders settings.");
			failed.store(true);
			return false;
		}
		logger::info("[Native Renderer] Observer owns this session. Open Shaders render hooks skipped.");
		return true;
	}

	void StartViewer() noexcept
	{
		try {
			const auto viewer = Viewer();
			if (viewer.empty())
				return;
			DEVMODEW mode{};
			mode.dmSize = static_cast<WORD>(sizeof(mode));
			auto args = std::format(L"\"{}\" --game {}", viewer.native(), GetCurrentProcessId());
			if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode))
				args += std::format(L" --resolution {}x{}", std::clamp(mode.dmPelsWidth, 640UL, 7680UL), std::clamp(mode.dmPelsHeight, 360UL, 4320UL));
			std::error_code ec;
			const auto settings = std::filesystem::absolute(Util::PathHelpers::GetSettingsUserPath(), ec);
			if (!ec && std::filesystem::is_regular_file(settings, ec))
				args += std::format(L" --illumination-settings \"{}\"", settings.native());

			wchar_t generation[2]{};
			if (GetEnvironmentVariableW(L"OPENSHADERS_NATIVE_FG", generation, 2) == 1 && generation[0] == L'1')
				args += L" --native-fg";

			STARTUPINFOW startup{};
			startup.cb = static_cast<DWORD>(sizeof(startup));
			PROCESS_INFORMATION process{};
			if (!CreateProcessW(viewer.c_str(), args.data(), nullptr, nullptr, FALSE, 0, nullptr,
					viewer.parent_path().c_str(), &startup, &process)) {
				const auto error = GetLastError();
				logger::error("[Native Renderer] Viewer launch failed ({}). Staying on the Skyrim window.", error);
				return;
			}
			CloseHandle(process.hThread);
			CloseHandle(process.hProcess);
			logger::info("[Native Renderer] Started viewer PID {} for game PID {}", process.dwProcessId, GetCurrentProcessId());
		} catch (const std::exception& e) {
			logger::error("[Native Renderer] Viewer launch failed: {}", e.what());
		}
	}
}
#endif
