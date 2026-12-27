#include "ShadowParabolicNullAccumulatorFix.h"

#include "Utils/Logging.h"

void ShadowParabolicNullAccumulatorFix::Install()
{
	stl::detour_thunk<BSParabolicCullingProcess_SetBackHemisphereAccumulator>(REL::RelocationID(101600, 108603));
}

void ShadowParabolicNullAccumulatorFix::BSParabolicCullingProcess_SetBackHemisphereAccumulator::thunk(void* a_this, void* a_accumulator)
{
	if (!a_this) {
		static Util::OnceFlag logged;
		if (spdlog::should_log(spdlog::level::debug) && logged.First())
			logger::debug("[EngineFixes] Skipped SetBackHemisphereAccumulator on a null culling process (light not yet initialized)");
		return;
	}
	func(a_this, a_accumulator);
}
