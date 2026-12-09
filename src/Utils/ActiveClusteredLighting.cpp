#include "ActiveClusteredLighting.h"

#include "Features/LightLimitFix.h"
#include "Globals.h"

bool ClusteredLighting::IsActive()
{
	return globals::features::lightLimitFix.loaded;
}

ClusteredLighting::PerFrame ClusteredLighting::GetActiveFrameData()
{
	return globals::features::lightLimitFix.GetCommonBufferData();
}

std::array<ID3D11ShaderResourceView*, 3> ClusteredLighting::GetActiveClusterViews()
{
	return globals::features::lightLimitFix.GetClusterViews();
}

bool ClusteredLighting::SunLitHairEnabled()
{
	return globals::features::lightLimitFix.settings.SunLitHair;
}
