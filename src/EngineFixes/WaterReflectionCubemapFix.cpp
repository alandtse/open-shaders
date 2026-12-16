#include "WaterReflectionCubemapFix.h"

#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "WaterReflectionSchedule.h"

namespace
{
	WaterReflectionClock captureClock;
	std::size_t remainingFaces = 0;

	/** @brief Builds a dynamic cubemap reflection the way TESWaterReflections' constructor builds an exterior water's, with no water material. */
	RE::TESWaterReflections* CreateDynamicReflections()
	{
		auto* reflections = RE::malloc<RE::TESWaterReflections>();
		if (!reflections)
			return nullptr;
		std::construct_at(reflections);
		stl::emplace_vtable(reflections);

		reflections->flags.set(RE::TESWaterReflections::Flags::kDynamicCubemap);
		for (std::uint32_t side = 0; side < std::size(reflections->cubeMapSides); ++side)
			reflections->cubeMapSides[side] = { side, 0.0f };
		reflections->IncRefCount();
		return reflections;
	}
}

void WaterReflectionCubemapFix::Install()
{
	stl::detour_thunk<Main_RenderWaterEffects>(REL::RelocationID(35561, 36560));
	stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);
}

bool WaterReflectionCubemapFix::IsExteriorReflectionCamera(const RE::NiAVObject* camera)
{
	return exteriorReflections && exteriorReflections->cubeMapCamera.get() == camera;
}

void WaterReflectionCubemapFix::ResetCubemapOnSceneChange()
{
	const auto tes = globals::game::tes;
	const auto renderer = globals::game::renderer;
	const auto context = globals::d3d::context;
	if (!tes || !renderer || !context)
		return;

	const auto interiorCell = tes->interiorCell;
	const auto worldSpace = interiorCell ? nullptr : tes->GetRuntimeData2().worldSpace;
	static const RE::TESObjectCELL* previousInteriorCell = nullptr;
	static const RE::TESWorldSpace* previousWorldSpace = nullptr;
	static bool initialized = false;
	if (initialized && interiorCell == previousInteriorCell && worldSpace == previousWorldSpace)
		return;

	auto& reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	for (auto* rtv : reflections.cubeSideRTV)
		if (!rtv)
			return;

	const float clear[4]{};
	for (auto* rtv : reflections.cubeSideRTV)
		context->ClearRenderTargetView(Util::AsReal(rtv), clear);

	captureCell = nullptr;
	previousInteriorCell = interiorCell;
	previousWorldSpace = worldSpace;
	initialized = true;
}

bool WaterReflectionCubemapFix::UpdateCaptureOrigin(const RE::NiAVObject* camera)
{
	// The reflection camera world transform still describes the previous draw here.
	static std::optional<RE::NiPoint3> previousOrigin;
	const auto origin = camera->local.translate;
	const bool relocated = !previousOrigin || previousOrigin->GetSquaredDistance(origin) > Util::ExteriorCellSize * Util::ExteriorCellSize;
	previousOrigin = origin;
	if (relocated && IsExteriorReflectionCamera(camera))
		remainingFaces = std::size(exteriorReflections->cubeMapSides);
	return relocated;
}

void WaterReflectionCubemapFix::RenderExteriorCubemap()
{
	// Dynamic Cubemaps and IBL read the cubemap every frame outdoors, but the engine renders it only for dynamic-cubemap water
	const auto sky = globals::game::sky;
	const auto state = globals::state;
	if (!sky || sky->mode.get() != RE::Sky::Mode::kFull || state->isMapMenuOpen || state->isLoadingMenuOpen || lastCubemapFrame == state->frameCount)
		return;

	const auto player = globals::game::player;
	const auto cell = player ? player->GetParentCell() : nullptr;
	const auto waterSystem = RE::TESWaterSystem::GetSingleton();
	if (!cell || !waterSystem)
		return;

	if (!exteriorReflections)
		exteriorReflections = CreateDynamicReflections();
	if (!exteriorReflections)
		return;

	constexpr float kExteriorRefreshSeconds = 1.0f;
	static float nextRefresh = 0.0f;
	if (cell != captureCell || remainingFaces == 0) {
		if (cell == captureCell && state->timer < nextRefresh) {
			captureClock.Defer(state->frameCount);
			return;
		}
		remainingFaces = std::size(exteriorReflections->cubeMapSides);
	}

	// TESWaterSystem::Update holds this lock while it updates the water's own reflections
	RE::BSSpinLockGuard guard(waterSystem->lock);
	exteriorReflections->UpdateActor();
	if (lastCubemapFrame != state->frameCount)
		return;
	captureCell = cell;
	if (--remainingFaces == 0)
		nextRefresh = state->timer + kExteriorRefreshSeconds;
}

void WaterReflectionCubemapFix::Main_RenderWaterEffects::thunk()
{
	ResetCubemapOnSceneChange();
	func();
	RenderExteriorCubemap();
}

void WaterReflectionCubemapFix::BSWaterShader_SetupGeometry::thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
{
	func(shader, pass, renderFlags);

	const auto tes = globals::game::tes;
	const auto renderer = globals::game::renderer;
	const auto shadowState = globals::game::shadowState;
	if (!tes || !renderer || !shadowState || globals::state->isMapMenuOpen)
		return;

	const auto& reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	GET_INSTANCE_MEMBER(PSTexture, shadowState);
	if (!REX::W32::AsReal(reflections.SRV) || REX::W32::AsReal(PSTexture[3]) != REX::W32::AsReal(reflections.SRV))
		return;

	if (!tes->interiorCell) {
		const auto player = globals::game::player;
		const auto cell = player ? player->GetParentCell() : nullptr;
		if (!cell || !cell->IsInteriorCell())
			return;
	}

	shadowState->SetPSTexture(3, nullptr);
}

uint WaterReflectionCubemapFix::GetCaptureFrame()
{
	return captureClock.Frame(globals::state->frameCount);
}

void WaterReflectionCubemapFix::OnCubemapRendered()
{
	lastCubemapFrame = globals::state->frameCount;
}
