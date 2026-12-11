#include "PlacedLightIntensity.h"

#include "Features/LightLimitFix/Common.h"
#include "Utils/MathUtils.h"

#include <cmath>

void Util::SanitizePlacedLightSettings(PlacedLightSettings& settings)
{
	settings.JsonPlacedLightIntensity =
		Util::ClampFiniteOrDefault(settings.JsonPlacedLightIntensity, kJsonPlacedLightIntensityMin, kJsonPlacedLightIntensityMax, 1.0f);
}

void Util::PlacedLightIntensity::Refresh()
{
	if (frameChecker.IsNewFrame())
		cache.clear();
}

bool Util::PlacedLightIntensity::IsPlacedLight(RE::BSLight* a_bsLight, RE::NiLight* a_niLight)
{
	if (!a_bsLight || !a_niLight || !a_bsLight->pointLight)
		return false;
	if (const auto it = cache.find(a_niLight); it != cache.end())
		return it->second;

	bool isJsonPlacedLight = false;
	if (const auto ownerRef = a_niLight->GetUserData()) {
		if (const auto ownerBase = ownerRef->GetObjectReference(); ownerBase && ownerBase->GetFormType() != RE::FormType::Light) {
			const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(a_niLight);
			if (runtimeData && runtimeData->lighFormId != 0) {
				const auto lighForm = RE::TESForm::LookupByID(runtimeData->lighFormId);
				isJsonPlacedLight = lighForm && lighForm->GetFormType() == RE::FormType::Light;
			}
		}
	}

	cache.insert_or_assign(a_niLight, isJsonPlacedLight);
	return isJsonPlacedLight;
}

void Util::PlacedLightIntensity::Apply(
	ClusteredLighting::LightData& a_light,
	const PlacedLightSettings& settings,
	RE::BSLight* a_bsLight,
	RE::NiLight* a_niLight,
	bool a_isPortalStrict,
	bool a_isInterior)
{
	if (std::abs(settings.JsonPlacedLightIntensity - 1.0f) <= 1e-4f)
		return;
	if (settings.JsonPlacedLightsInteriorsOnly && !a_isInterior)
		return;
	if (settings.JsonPlacedLightsPortalStrictOnly && !a_isPortalStrict)
		return;
	if (!IsPlacedLight(a_bsLight, a_niLight))
		return;

	a_light.fade *= settings.JsonPlacedLightIntensity;
}
