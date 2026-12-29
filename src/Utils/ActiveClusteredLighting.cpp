#include "ActiveClusteredLighting.h"

#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Features/LightLimitFix.h"
#include "Features/NativeLLF/NativeLightRenderer.h"
#include "Globals.h"

namespace
{
	NativeLLF::LightingRenderer* nativeRenderer = nullptr;
}

void ClusteredLighting::SelectNativeRenderer()
{
	nativeRenderer = &NativeLLF::GetRenderer();
}

bool ClusteredLighting::IsActive()
{
	return globals::features::lightLimitFix.loaded || nativeRenderer;
}

ClusteredLighting::PerFrame ClusteredLighting::GetActiveFrameData()
{
	if (nativeRenderer)
		return nativeRenderer->GetCommonBufferData();
	return globals::features::lightLimitFix.GetCommonBufferData();
}

std::array<ID3D11ShaderResourceView*, 3> ClusteredLighting::GetActiveClusterViews()
{
	if (nativeRenderer)
		return nativeRenderer->GetClusterViews();
	return globals::features::lightLimitFix.GetClusterViews();
}

bool ClusteredLighting::HasActiveLightData(const std::array<ID3D11ShaderResourceView*, 3>& views)
{
	return views[0] && ((views[1] && views[2]) ||
						   (nativeRenderer && !nativeRenderer->GetCommonBufferData().ClusterSize[0]));
}

void ClusteredLighting::BindTracedVisibilityCompute(ID3D11DeviceContext* context)
{
	if (nativeRenderer)
		globals::features::dx12NativeScene().BindTracedVisibilityCompute(context);
}

void ClusteredLighting::BindTracedVisibilityPixel(ID3D11DeviceContext* context)
{
	if (nativeRenderer)
		globals::features::dx12NativeScene().BindTracedVisibilityPixel(context);
}

void ClusteredLighting::AppendShaderDefines(std::vector<std::pair<const char*, const char*>>& defines)
{
	if (IsActive())
		defines.emplace_back("LIGHT_LIMIT_FIX", "");
	if (nativeRenderer)
		defines.emplace_back("NATIVE_LLF", "1");
}

bool ClusteredLighting::SunLitHairEnabled()
{
	if (nativeRenderer)
		return nativeRenderer->SunLitHairEnabled();
	return globals::features::lightLimitFix.settings.SunLitHair;
}
