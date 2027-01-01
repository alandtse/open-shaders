#include "NativeSession.h"

#ifdef OS_NATIVE_RENDERER
#	include "NativeBundle.h"
#	include "Utils/FileSystem.h"

#	include <algorithm>
#	include <atomic>
#	include <filesystem>
#	include <format>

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
		if (runtime.major() != 1 || (runtime.minor() != 5 && runtime.minor() != 6) || !Ready() || !RegisterObserver()) {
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
