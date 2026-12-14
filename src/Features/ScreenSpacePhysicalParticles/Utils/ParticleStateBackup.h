#pragma once

#include "Utils/D3D11StateBackup.h"
#include <array>
#include <winrt/base.h>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Saves and restores the D3D11 state, including geometry, hull, domain and stream-output, that SSPP draws mutate. */
	class ParticleStateBackup
	{
	public:
		/** @brief Saves the context's state and unbinds the stages SSPP replaces. */
		explicit ParticleStateBackup(ID3D11DeviceContext* a_context) :
			context(a_context)
		{
			backup.Save(context);
			context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, backup.csUAVCount, omUAVs.data());
			context->GSGetShader(gs.put(), nullptr, nullptr);
			context->GSGetConstantBuffers(0, static_cast<UINT>(gsCBs.size()), gsCBs.data());
			context->GSGetShaderResources(0, static_cast<UINT>(gsSRVs.size()), gsSRVs.data());
			context->HSGetShader(hs.put(), nullptr, nullptr);
			context->DSGetShader(ds.put(), nullptr, nullptr);
			context->GetPredication(predicate.put(), &predicateValue);
			context->SetPredication(nullptr, FALSE);
			context->GSSetShader(nullptr, nullptr, 0);
			context->HSSetShader(nullptr, nullptr, 0);
			context->DSSetShader(nullptr, nullptr, 0);
		}

		~ParticleStateBackup()
		{
			std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> noUAVs{};
			context->CSSetUnorderedAccessViews(0, backup.csUAVCount, noUAVs.data(), nullptr);
			context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, backup.csUAVCount, noUAVs.data(), nullptr);
			backup.Restore(context);
			UINT rtvCount = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
			while (rtvCount > 0 && !backup.omRTVs[rtvCount - 1])
				--rtvCount;
			context->OMSetRenderTargetsAndUnorderedAccessViews(rtvCount, backup.omRTVs, backup.omDSV,
				rtvCount, backup.csUAVCount - rtvCount, omUAVs.data() + rtvCount, nullptr);
			context->GSSetShader(gs.get(), nullptr, 0);
			context->GSSetConstantBuffers(0, static_cast<UINT>(gsCBs.size()), gsCBs.data());
			context->GSSetShaderResources(0, static_cast<UINT>(gsSRVs.size()), gsSRVs.data());
			context->HSSetShader(hs.get(), nullptr, 0);
			context->DSSetShader(ds.get(), nullptr, 0);
			context->SetPredication(predicate.get(), predicateValue);
			for (auto* view : omUAVs)
				if (view)
					view->Release();
			for (auto* buffer : gsCBs)
				if (buffer)
					buffer->Release();
			for (auto* view : gsSRVs)
				if (view)
					view->Release();
		}

		ParticleStateBackup(const ParticleStateBackup&) = delete;
		ParticleStateBackup& operator=(const ParticleStateBackup&) = delete;

	private:
		ID3D11DeviceContext* context;
		Util::D3D11FullStateBackup backup;
		winrt::com_ptr<ID3D11GeometryShader> gs;
		winrt::com_ptr<ID3D11HullShader> hs;
		winrt::com_ptr<ID3D11DomainShader> ds;
		winrt::com_ptr<ID3D11Predicate> predicate;
		BOOL predicateValue{};
		std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> omUAVs{};
		std::array<ID3D11Buffer*, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> gsCBs{};
		std::array<ID3D11ShaderResourceView*, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> gsSRVs{};
	};
}
