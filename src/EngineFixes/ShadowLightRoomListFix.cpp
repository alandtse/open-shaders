#include "ShadowLightRoomListFix.h"

#include "Globals.h"

void ShadowLightRoomListFix::Install()
{
	stl::detour_thunk<EnableLight>(REL::RelocationID(99708, 106342));
}

void ShadowLightRoomListFix::EnableLight::thunk(RE::ShadowSceneNode* shadowSceneNode, RE::BSLight* light)
{
	if (!light->IsShadowLight()) {
		func(shadowSceneNode, light);
		return;
	}

	// The engine can release the light's last reference during the call.
	const RE::NiPointer<RE::BSLight> lightReference(light);
	auto* shadowLight = static_cast<RE::BSShadowLight*>(light);
	auto& rooms = globals::game::isVR ? shadowLight->GetVRRuntimeData().sceneAccumArray : shadowLight->GetRuntimeData().sceneAccumArray;
	const auto staleCount = rooms.size();
	func(shadowSceneNode, light);

	// A hidden or faded light adds nothing and must keep its list: an empty one makes the light draw the whole scene.
	if (staleCount == 0 || rooms.size() <= staleCount)
		return;
	std::move(rooms.begin() + staleCount, rooms.end(), rooms.begin());
	rooms.resize(rooms.size() - staleCount);
}
