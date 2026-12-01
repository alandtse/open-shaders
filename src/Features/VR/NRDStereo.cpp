#include "NRDStereo.h"
#include "Buffer.h"
#include "Features/NRD.h"
#include "Features/NRD/Policy.h"
#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Util.h"

namespace NRDStereo
{
	using NRDRendering::ActiveSize;
	using NRDRendering::BindEye;
	using NRDRendering::FullSize;
	using NRDRendering::Input;
	namespace
	{
		uint32_t eye = 0;
		bool scopeActive = false;
		bool invalidate = true;
		NRD* currentService = nullptr;
		std::unique_ptr<NRD> rightNRD;
		uint32_t primaryGeneration = 0;
		constexpr uint32_t kCropDepthSRVSlot = 31;
		constexpr uint32_t kCropDepthUAVSlot = 7;
		struct CropTexture
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
			D3D11_TEXTURE2D_DESC desc{};
			DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
		};
		winrt::com_ptr<ID3D11ComputeShader> cropDepthCS;
		std::array<CropTexture, static_cast<size_t>(Input::Count)> crops;
	}
	EyeScope::EyeScope(NRD& primary, uint32_t eyeIndex)
	{
		if (scopeActive || eyeIndex >= Util::EyeCount())
			throw std::invalid_argument("NRD: invalid or nested eye scope");
		if (invalidate) {
			rightNRD.reset();
			crops = {};
			cropDepthCS = nullptr;
			invalidate = false;
		}
		if (eyeIndex && primary.loaded) {
			if (!rightNRD) {
				auto pending = std::make_unique<NRD>();
				pending->loaded = true;
				pending->settings = primary.settings;
				pending->SetupResources();
				rightNRD = std::move(pending);
				primaryGeneration = primary.GetHistoryGeneration();
			}
			if (primaryGeneration != primary.GetHistoryGeneration()) {
				rightNRD->OnSceneTransitionReset(false);
				primaryGeneration = primary.GetHistoryGeneration();
			}
			rightNRD->settings = primary.settings;
		} else if (!primary.loaded) {
			rightNRD.reset();
		}
		eye = eyeIndex;
		currentService = eye ? rightNRD.get() : &primary;
		scopeActive = true;
	}

	EyeScope::~EyeScope()
	{
		NRDRendering::UnbindEye();
		currentService = nullptr;
		eye = 0;
		scopeActive = false;
	}

	uint32_t Eye() { return eye; }
	NRD* CurrentService() { return currentService; }
	void InvalidateStereo() { invalidate = true; }
	NRD* RightNRD() { return rightNRD.get(); }
	const NRD* RightNRDDebug() { return !invalidate && rightNRD && rightNRD->texNRDViewZ ? rightNRD.get() : nullptr; }
	ID3D11ShaderResourceView* Crop(Input slot, ID3D11ShaderResourceView* source)
	{
		if (!globals::game::isVR || !source)
			return source;
		winrt::com_ptr<ID3D11Resource> resource;
		source->GetResource(resource.put());
		auto tex = resource.as<ID3D11Texture2D>();
		D3D11_TEXTURE2D_DESC d{};
		tex->GetDesc(&d);
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		source->GetDesc(&view);
		if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || view.Texture2D.MostDetailedMip != 0 || d.SampleDesc.Count != 1 || d.ArraySize != 1)
			throw std::runtime_error("NRD: unsupported packed stereo input texture");
		auto full = FullSize();
		auto active = ActiveSize();
		const UINT w = static_cast<UINT>(full.x), h = static_cast<UINT>(full.y);
		const UINT aw = static_cast<UINT>(active.x), ah = static_cast<UINT>(active.y), x = eye * aw;
		if (!NRDPolicy::ValidExtent(w, h) || !NRDPolicy::ValidCrop(aw, ah, x, d.Width, d.Height) || aw > w || ah > h || slot >= Input::Count)
			throw std::runtime_error("NRD: packed stereo input extent mismatch");
		auto& c = crops[static_cast<size_t>(slot)];
		if (slot == Input::Depth) {
			if (!c.texture || !c.srv || !c.uav || c.desc.Width != w || c.desc.Height != h) {
				c = {};
				D3D11_TEXTURE2D_DESC cd{};
				cd.Width = w;
				cd.Height = h;
				cd.MipLevels = 1;
				cd.ArraySize = 1;
				cd.Format = DXGI_FORMAT_R32_FLOAT;
				cd.SampleDesc.Count = 1;
				cd.Usage = D3D11_USAGE_DEFAULT;
				cd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				auto* device = globals::d3d::device;
				DX::ThrowIfFailed(device->CreateTexture2D(&cd, nullptr, c.texture.put()));
				Util::SetResourceName(c.texture.get(), "NRDStereo::CropDepthTexture");
				DX::ThrowIfFailed(device->CreateShaderResourceView(c.texture.get(), nullptr, c.srv.put()));
				Util::SetResourceName(c.srv.get(), "NRDStereo::CropDepthSRV");
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(c.texture.get(), nullptr, c.uav.put()));
				Util::SetResourceName(c.uav.get(), "NRDStereo::CropDepthUAV");
				c.desc = cd;
			}
			if (!cropDepthCS)
				cropDepthCS.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VR\\NRDCropEyeDepth.cs.hlsl", {}, "cs_5_0")));
			if (!cropDepthCS)
				throw std::runtime_error("NRD: stereo depth crop shader failed");
			CS_GPU_PASS("NRDStereo::CropDepth");
			auto* ctx = globals::d3d::context;
			BindEye();
			ID3D11UnorderedAccessView* uav = c.uav.get();
			ctx->CSSetShaderResources(kCropDepthSRVSlot, 1, &source);
			ctx->CSSetUnorderedAccessViews(kCropDepthUAVSlot, 1, &uav, nullptr);
			ctx->CSSetShader(cropDepthCS.get(), nullptr, 0);
			ctx->Dispatch(NRDPolicy::DispatchGroups(w), NRDPolicy::DispatchGroups(h), 1);
			source = nullptr;
			uav = nullptr;
			ctx->CSSetShaderResources(kCropDepthSRVSlot, 1, &source);
			ctx->CSSetUnorderedAccessViews(kCropDepthUAVSlot, 1, &uav, nullptr);
			return c.srv.get();
		}

		if (!c.texture || !c.srv || c.desc.Width != w || c.desc.Height != h || c.desc.Format != d.Format || c.viewFormat != view.Format) {
			c = {};
			d.Width = w;
			d.Height = h;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			d.CPUAccessFlags = 0;
			d.MiscFlags = 0;
			view.Texture2D.MipLevels = 1;
			DX::ThrowIfFailed(globals::d3d::device->CreateTexture2D(&d, nullptr, c.texture.put()));
			Util::SetResourceName(c.texture.get(), "NRDStereo::CropInputTexture");
			DX::ThrowIfFailed(globals::d3d::device->CreateShaderResourceView(c.texture.get(), &view, c.srv.put()));
			Util::SetResourceName(c.srv.get(), "NRDStereo::CropInputSRV");
			c.desc = d;
			c.viewFormat = view.Format;
		}
		const D3D11_BOX box{ x, 0, 0, x + aw, ah, 1 };
		globals::d3d::context->CopySubresourceRegion(c.texture.get(), 0, 0, 0, 0, tex.get(), 0, &box);
		return c.srv.get();
	}
}
