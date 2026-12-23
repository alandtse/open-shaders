#include "SunCasterListRaceFix.h"

void SunCasterListRaceFix::Install()
{
	if (!REL::Module::IsVR())
		return;
	stl::write_thunk_call<Main_PostReloadInit_ForceSunShadowUpdate>(REL::Offset(0x5bd864).address());
}

void SunCasterListRaceFix::Main_PostReloadInit_ForceSunShadowUpdate::thunk()
{
	static REL::Relocation<std::uint32_t*> nextSunShadowUpdateFrame{ REL::Offset(0x3485798) };
	*nextSunShadowUpdateFrame = 0;
}
