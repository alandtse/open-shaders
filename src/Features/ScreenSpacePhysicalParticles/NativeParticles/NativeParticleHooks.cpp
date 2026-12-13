#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Globals.h"
#include "NativeParticles.h"

#include <RE/N/NiPSysData.h>

namespace ScreenSpacePhysicalParticles
{
	struct NativeParticles::Hooks
	{
		static void thunk(RE::NiParticleSystem* system, float time)
		{
			if (!globals::features::screenSpacePhysicalParticles.IsEnabled()) {
				func(system, time);
				return;
			}
			auto& owner = GetSingleton();
			const bool measuring = owner.measureHook.load(std::memory_order_relaxed);
			const auto started = measuring ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
			const SKSE::stl::scope_exit timing{ [&] {
				if (!measuring)
					return;
				owner.measuredUpdates.fetch_add(1, std::memory_order_relaxed);
				owner.updateNanoseconds.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
													  std::chrono::steady_clock::now() - started)
													  .count(),
					std::memory_order_relaxed);
			} };
			bool pendingBatch = false;
			if (owner.accepting.load(std::memory_order_acquire) &&
				std::string_view(system->GetRTTI()->GetName()) == "NiParticleSystem") {
				auto* data = system->GetParticlesRuntimeData().particleData.get();
				pendingBatch = data && std::string_view(data->GetRTTI()->GetName()) == "NiPSysData" &&
				               data->GetPSysRuntimeData().addedParticleCount != 0;
			}
			func(system, time);
			if (!pendingBatch)
				return;
			auto* data = system->GetParticlesRuntimeData().particleData.get();
			if (data && data->GetParticlesRuntimeData().numVertices &&
				std::string_view(data->GetRTTI()->GetName()) == "NiPSysData")
				owner.Capture(system);
		}
		static inline std::size_t size = REL::Relocate<std::size_t>(0x39, 0x39, 0x3A);
		static inline REL::Relocation<decltype(thunk)> func;
		static inline bool installed{};
	};

	void NativeParticles::InstallHooks()
	{
		if (Hooks::installed)
			return;
		(void)GetSingleton();
		stl::write_vfunc<RE::NiParticleSystem, Hooks>();
		Hooks::installed = true;
		logger::info("[SSPP Native] System-update takeover hook installed");
	}

	bool NativeParticles::HooksInstalled() noexcept { return Hooks::installed; }
}
