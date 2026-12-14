#include "ShadowmapCascadeFrustumFix.h"

#include "ShadowmapCascadeFrustum.h"

void ShadowmapCascadeFrustumFix::Install()
{
	if (globals::game::isVR)
		stl::write_vfunc<0x10, BSShadowDirectionalLight_UpdateCamera>(RE::VTABLE_BSShadowDirectionalLight[0]);
}

bool ShadowmapCascadeFrustumFix::BSShadowDirectionalLight_UpdateCamera::thunk(RE::BSShadowDirectionalLight* dirLight, const RE::NiCamera* viewCamera)
{
	if (disabledForTesting || !viewCamera)
		return func(dirLight, viewCamera);

	auto& frustum = const_cast<RE::NiCamera*>(viewCamera)->GetRuntimeData2().viewFrustum;
	const auto original = frustum;

	frustum = ShadowmapCascadeFrustum::Symmetrize(original);

	const bool result = func(dirLight, viewCamera);
	frustum = original;
	return result;
}
