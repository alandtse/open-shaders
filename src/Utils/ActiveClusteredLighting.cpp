#include "ActiveClusteredLighting.h"

#include "Features/DX12/DX12Control.h"
#include "Features/LightLimitFix.h"
#include "Features/NativeLLF/NativeLightRenderer.h"
#include "Features/NativeLLF/NativeLightingFeature.h"
#include "Globals.h"

bool ClusteredLighting::IsActive()
{
	return globals::features::dx12Control.UsesNativeLLF() ? globals::features::nativeLLF().loaded : globals::features::lightLimitFix.loaded;
}

ClusteredLighting::PerFrame ClusteredLighting::GetActiveFrameData()
{
	if (globals::features::dx12Control.UsesNativeLLF())
		return NativeLLF::GetRenderer().GetCommonBufferData();
	return globals::features::lightLimitFix.GetCommonBufferData();
}

std::array<ID3D11ShaderResourceView*, 3> ClusteredLighting::GetActiveClusterViews()
{
	if (globals::features::dx12Control.UsesNativeLLF())
		return globals::features::nativeLLF().loaded ? NativeLLF::GetRenderer().GetClusterViews() :
		                                             std::array<ID3D11ShaderResourceView*, 3>{};
	return globals::features::lightLimitFix.GetClusterViews();
}

bool ClusteredLighting::SupportsLocalVolumeLights()
{
	return !globals::features::dx12Control.UsesNativeLLF() && globals::features::lightLimitFix.loaded;
}

std::array<ID3D11ShaderResourceView*, 3> ClusteredLighting::GetVolumeClusterViews()
{
	return SupportsLocalVolumeLights() ? globals::features::lightLimitFix.GetClusterViews() : std::array<ID3D11ShaderResourceView*, 3>{};
}

bool ClusteredLighting::HasVolumeClusterViews(const std::array<ID3D11ShaderResourceView*, 3>& views)
{
	return SupportsLocalVolumeLights() && views[0] && views[1] && views[2];
}

bool ClusteredLighting::BindActiveVolumeShadowResourcesCS()
{
	// The surface DXR visibility atlas is not a volumetric receiver publication.
	return SupportsLocalVolumeLights() && globals::features::lightLimitFix.BindShadowResourcesCS();
}

bool ClusteredLighting::SunLitHairEnabled()
{
	if (globals::features::dx12Control.UsesNativeLLF())
		return NativeLLF::GetRenderer().SunLitHairEnabled();
	return globals::features::lightLimitFix.settings.SunLitHair;
}
