#pragma once

#include <d3d11_4.h>
#include <d3d12.h>
#include <string>
#include <winrt/base.h>

class WrappedResource
{
public:
	// a_name follows Util::SetResourceName's "Feature::Name" convention; views get " SRV"/
	// " UAV"/" RTV" suffixes. Pass empty to leave resources unnamed.
	WrappedResource(D3D11_TEXTURE2D_DESC a_texDesc, ID3D11Device5* a_d3d11Device, ID3D12Device* a_d3d12Device, const std::string& a_name = {});
	~WrappedResource();
	WrappedResource(const WrappedResource&) = delete;
	WrappedResource& operator=(const WrappedResource&) = delete;

	ID3D11Texture2D* resource11 = nullptr;
	ID3D11ShaderResourceView* srv = nullptr;
	ID3D11UnorderedAccessView* uav = nullptr;
	ID3D11RenderTargetView* rtv = nullptr;
	winrt::com_ptr<ID3D12Resource> resource;
};
