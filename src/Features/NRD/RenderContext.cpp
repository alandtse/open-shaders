#include "RenderContext.h"
#include "Buffer.h"
#include "Features/NRD.h"
#include "Features/VR/NRDStereo.h"
#include "Globals.h"
#include "Policy.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

namespace NRDRendering
{
	namespace
	{
		std::unique_ptr<ConstantBuffer> eyeCB;
	}
	uint32_t Eye() { return NRDStereo::Eye(); }
	NRD* Service()
	{
		if (globals::game::isVR)
			return NRDStereo::CurrentService();
		return &globals::features::nrd;
	}
	void EyeTextureDesc(D3D11_TEXTURE2D_DESC& desc) { desc.Width = Util::EyeWidth(desc.Width); }
	float2 FullSize()
	{
		auto tex = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture;
		D3D11_TEXTURE2D_DESC d{};
		if (tex)
			Util::AsReal(tex)->GetDesc(&d);
		EyeTextureDesc(d);
		return { float(d.Width), float(d.Height) };
	}
	float2 ActiveSize()
	{
		auto full = FullSize();
		auto packed = full;
		packed.x *= static_cast<float>(Util::EyeCount());
		auto active = Util::ConvertToDynamic(packed, true);
		active.x = Util::EyeWidth(active.x);
		if (full.x < 1.0f || full.y < 1.0f)
			return { 0.f, 0.f };
		return { std::clamp(std::floor(active.x), 1.f, std::max(full.x, 1.f)), std::clamp(std::floor(active.y), 1.f, std::max(full.y, 1.f)) };
	}
	ID3D11ShaderResourceView* Crop(Input slot, ID3D11ShaderResourceView* source) { return globals::game::isVR ? NRDStereo::Crop(slot, source) : source; }
	void BindEye()
	{
		struct alignas(16) Constants
		{
			uint32_t eye, offset, width, height;
		};
		static_assert(sizeof(Constants) == 16);
		if (!eyeCB) {
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = sizeof(Constants);
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			eyeCB = std::make_unique<ConstantBuffer>(d, "NRD eye-local constants");
		}
		const auto active = ActiveSize();
		Constants c{ Eye(), Eye() * static_cast<uint32_t>(active.x), static_cast<uint32_t>(active.x), static_cast<uint32_t>(active.y) };
		eyeCB->Update(c);
		auto* cb = eyeCB->CB();
		globals::d3d::context->CSSetConstantBuffers(NRDPolicy::kEyeConstantSlot, 1, &cb);
	}
	void UnbindEye()
	{
		ID3D11Buffer* nullCB = nullptr;
		globals::d3d::context->CSSetConstantBuffers(NRDPolicy::kEyeConstantSlot, 1, &nullCB);
	}
	void ClearComputeBindings()
	{
		auto* ctx = globals::d3d::context;
		ID3D11ShaderResourceView* srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
		ID3D11UnorderedAccessView* uavs[D3D11_1_UAV_SLOT_COUNT]{};
		const uint32_t maxUAVs = globals::d3d::device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
		ctx->CSSetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srvs);
		ctx->CSSetUnorderedAccessViews(0, maxUAVs, uavs, nullptr);
		ctx->CSSetShader(nullptr, nullptr, 0);
		UnbindEye();
	}
	bool ShouldDeferAllocation()
	{
		return globals::state->IsMainOrLoadingMenuOpen() || (globals::shaderCache && globals::shaderCache->IsCompiling());
	}
}
