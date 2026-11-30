#include "FeatureBuffer.h"

#include <array>

#include "Features/Bloom.h"
#include "Features/CSUtility.h"
#include "Features/CloudRelight.h"
#include "Features/CloudShadows.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedTranslucency.h"
#include "Features/FoliageLighting.h"
#include "Features/GrassCollision.h"
#include "Features/GrassLighting.h"
#include "Features/HairSpecular.h"
#include "Features/HorizonFix.h"
#include "Features/IBL.h"
#include "Features/LODBlending.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalSky.h"
#include "Features/PostProcessing.h"
#include "Features/ProceduralAurora.h"
#include "Features/ProceduralSun.h"
#include "Features/RainRefraction.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceReflections.h"
#include "Features/Skin.h"
#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainVariation.h"
#include "Features/VanillaFresnel.h"
#include "Features/ViewAtmosphere.h"
#include "Features/WetnessEffects.h"
#include "Features/Wind/Wind.h"
#include "TruePBR.h"
#include "Utils/Game.h"

template <class... Ts>
std::pair<unsigned char*, size_t> _GetFeatureBufferData(Ts... feat_datas)
{
	// The packed size is a compile-time constant, so reuse one aligned, thread-local buffer
	// instead of allocating/freeing every UpdateSharedData call. The returned pointer is
	// non-owning and must NOT be deleted by the caller.
	constexpr size_t totalSize = (... + sizeof(Ts));
	alignas(16) static thread_local std::array<unsigned char, totalSize> storage;
	size_t offset = 0;

	([&] {
		*reinterpret_cast<decltype(feat_datas)*>(storage.data() + offset) = feat_datas;
		offset += sizeof(decltype(feat_datas));
	}(),
		...);

	return std::make_pair(storage.data(), storage.size());
}

std::pair<unsigned char*, size_t> GetFeatureBufferData(bool a_inWorld)
{
	const auto& bloomSettings = globals::features::csUtility.settings.bloomEnhancement;
	return _GetFeatureBufferData(
		globals::features::grassLighting.settings,
		globals::features::extendedMaterials.settings,
		globals::features::dynamicCubemaps.settings,
		globals::features::terrainShadows.GetCommonBufferData(),
		globals::features::lightLimitFix.GetCommonBufferData(),
		globals::features::wetnessEffects.GetCommonBufferData(),
		globals::features::skylighting.GetCommonBufferData(a_inWorld),
		globals::features::cloudShadows.GetCommonBufferData(),
		globals::features::cloudRelight.GetCommonBufferData(),
		globals::features::proceduralSun.GetCommonBufferData(),
		globals::features::lodBlending.settings,
		globals::features::hairSpecular.settings,
		globals::features::terrainVariation.settings,
		globals::features::ibl.GetCommonBufferData(),
		globals::features::extendedTranslucency.GetCommonBufferData(),
		globals::features::csUtility.GetCommonBufferData(),
		globals::features::wind.GetCommonBufferData(),
		globals::features::linearLighting.GetCommonBufferData(),
#if defined(ENABLE_EFFECTS11)
		globals::features::effects11.GetCommonBufferData(),
#else
		// Effects11::PerFrame keeps this cbuffer slot's size/offset stable across the
		// ENABLE_EFFECTS11 build gate; the type is declared unconditionally in
		// Effects11.h even though the feature instance only exists when the gate is on.
		Effects11::PerFrame{},
#endif
		globals::features::terrainBlending.settings,
		globals::features::exponentialHeightFog.GetCommonBufferData(),
		globals::features::truePBR.settings,
		globals::features::foliageLighting.GetCommonBufferData(),
		globals::features::skin.GetCommonBufferData(),
		globals::features::vanillaFresnel.settings,
		Bloom::GetCommonBufferData(bloomSettings),
		globals::features::postProcessing.GetCommonBufferData(),
		globals::features::grassCollision.GetCommonBufferData(),
		globals::features::horizonFix.GetCommonBufferData(),
		globals::features::physicalSky.cbData,
		globals::features::rainRefraction.GetCommonBufferData(),
		globals::features::viewAtmosphere.settings,
		globals::features::proceduralAurora.GetCommonBufferData(),
		globals::features::snowCover.GetCommonBufferData(a_inWorld),
		globals::features::screenSpaceGI.GetCommonBufferData(),
		globals::features::screenSpaceReflections.GetCommonBufferData());
}
