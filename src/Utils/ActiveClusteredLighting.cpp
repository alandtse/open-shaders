#include "ActiveClusteredLighting.h"

#include "Features/DX12/DX12Control.h"
#include "Features/LightLimitFix.h"
#include "Features/NativeLLF/NativeLightRenderer.h"
#include "Features/NativeLLF/NativeLightingFeature.h"
#include "Globals.h"

bool ClusteredLighting::IsActive()
{
	return globals::features::dx12Control.UsesNativeLLF() || globals::features::lightLimitFix.loaded;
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
		return NativeLLF::GetRenderer().GetClusterViews();
	return globals::features::lightLimitFix.GetClusterViews();
}

bool ClusteredLighting::HasActiveLightData(const std::array<ID3D11ShaderResourceView*, 3>& views)
{
	if (!views[0] || !IsActive())
		return false;
	return (views[1] && views[2]) ||
	       (globals::features::dx12Control.UsesNativeLLF() && !NativeLLF::GetRenderer().GetCommonBufferData().ClusterSize[0]);
}

void ClusteredLighting::AppendShaderDefines(std::vector<std::pair<const char*, const char*>>& defines)
{
	if (IsActive())
		defines.emplace_back("LIGHT_LIMIT_FIX", "");
	if (globals::features::dx12Control.UsesNativeLLF())
		defines.emplace_back("NATIVE_LLF", "1");
}

bool ClusteredLighting::BindActiveVolumeShadowResourcesCS()
{
	return !globals::features::dx12Control.UsesNativeLLF() && globals::features::lightLimitFix.loaded &&
	       globals::features::lightLimitFix.BindShadowResourcesCS();
}

bool ClusteredLighting::SunLitHairEnabled()
{
	if (globals::features::dx12Control.UsesNativeLLF())
		return NativeLLF::GetRenderer().SunLitHairEnabled();
	return globals::features::lightLimitFix.settings.SunLitHair;
}
