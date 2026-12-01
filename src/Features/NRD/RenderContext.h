#pragma once
#include <d3d11.h>
struct NRD;
namespace NRDRendering
{
	enum class Input : uint32_t
	{
		Depth,
		Normal,
		Main,
		Albedo,
		Masks,
		Motion,
		Count
	};
	uint32_t Eye();
	float2 FullSize();
	float2 ActiveSize();
	void EyeTextureDesc(D3D11_TEXTURE2D_DESC& desc);
	ID3D11ShaderResourceView* Crop(Input slot, ID3D11ShaderResourceView* source);
	void BindEye();
	void UnbindEye();
	/** @brief Active NRD service; null when the selected eye has no service. */
	NRD* Service();
	void ClearComputeBindings();
	bool ShouldDeferAllocation();
}
