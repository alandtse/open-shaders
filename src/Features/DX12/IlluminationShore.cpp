#include "IlluminationShore.h"

#include "Globals.h"
#include "IlluminationMaterialPolicy.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <algorithm>
#include <utility>

namespace DX12
{
	namespace
	{
		constexpr UINT kSharedSlot = 5;
		using WaterFlag = SIE::ShaderCache::WaterShaderFlags;
		using WaterTechnique = SIE::ShaderCache::WaterShaderTechniques;
	}

	void IlluminationShore::UpdateShaders()
	{
		shaders.Update([this](Util::AsyncShaderSet& queue) {
			using Defines = Util::AsyncShaderSet::Defines;
			const std::array<Defines, Count> layouts{
				Defines{}, Defines{ { "FLOWMAP", "" } }, Defines{ { "LOCAL_SPECULAR", "" } },
				Defines{ { "FLOWMAP", "" }, { "LOCAL_SPECULAR", "" } },
				Defines{ { "SIMPLE", "" } }, Defines{ { "STENCIL", "" } }, Defines{ { "LOD", "" } }
			};
			for (size_t i = 0; i < layouts.size(); ++i) {
				const auto& defines = layouts[i];
				queue.Add<ID3D11HullShader>(stages[i].hull, L"Data\\Shaders\\DX12NativeScene\\LiftWater.hlsl", defines);
				queue.Add<ID3D11DomainShader>(stages[i].domain, L"Data\\Shaders\\DX12NativeScene\\LiftWater.hlsl", defines);
			}
		});
	}

	void IlluminationShore::SetupResources()
	{
		ClearShaderCache();
		if (!globals::d3d::device || !globals::d3d::context)
			return;
		constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ShoreBatch>(), "IlluminationShore::Placements");
		UpdateShaders();
	}

	void IlluminationShore::ClearShaderCache()
	{
		End();
		Reset();
		ready = false;
		shaders.Cancel();
		stages = {};
	}

	void IlluminationShore::Reset()
	{
		active = false;
		pending = {};
		previousTime = 0;
	}

	void IlluminationShore::BeginWorld()
	{
		if (!constants || globals::game::isVR)
			return;
		UpdateShaders();
		ready = std::ranges::all_of(stages, [](const auto& pair) { return pair.hull && pair.domain; });
		// Animated sheets can draw after water. Use last frame's static rig transforms in every pass.
		active = ready && pending.controls.x > 0;
		if (active) {
			pending.controls.y = previousTime;
			constants->Update(pending);
		}
		previousTime = globals::state->timer;
		pending = {};
	}

	bool IlluminationShore::Capture(const RE::NiAVObject& rig, uint32_t flags)
	{
		if (!ready)
			return false;
		const auto& t = rig.world;
		const auto& p = t.translate;
		const auto& cam = globals::game::frameBufferCached.nonVR.CameraPosAdjust;
		return pending.Add({ p.x, p.y, p.z }, t.scale, { t.rotate.entry[0][0], t.rotate.entry[1][0] },
			(flags & kIlluminationCurvedShore) != 0, { cam.x, cam.y, cam.z });
	}

	bool IlluminationShore::Begin(const RE::BSRenderPass& pass)
	{
		const auto* state = globals::state;
		return active && state && pass.geometry && IsIlluminationWorldDraw(*state) &&
		       !(state->currentVertexDescriptor & uint32_t(WaterFlag::Interior)) && !Util::IsShadowMapPass();
	}

	void IlluminationShore::Bind()
	{
		auto* state = globals::state;
		if (bound || !state->customVertexShader || !state->customPixelShader ||
			globals::game::shadowState->GetRuntimeData().topology != REX::W32::D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
			return;
		auto* context = globals::d3d::context;
		winrt::com_ptr<ID3D11VertexShader> vertex;
		context->VSGetShader(vertex.put(), nullptr, nullptr);
		if (vertex.get() != Util::AsReal(state->customVertexShader->shader))
			return;

		// Match GetWaterShaderDefines. Local lights omit MPosition, flow adds another texcoord.
		constexpr uint32_t kTechniqueShift = 11;
		constexpr uint32_t kTechniqueMask = 0xF;
		const uint32_t descriptor = state->modifiedVertexDescriptor;
		const uint32_t technique = (descriptor >> kTechniqueShift) & kTechniqueMask;
		Layout layout;
		if (technique == uint32_t(WaterTechnique::Stencil))
			layout = Stencil;
		else if (technique == uint32_t(WaterTechnique::Simple))
			layout = Simple;
		else if (technique == uint32_t(WaterTechnique::Lod))
			layout = Lod;
		else if (technique <= uint32_t(WaterTechnique::Underwater)) {
			const bool flow = descriptor & uint32_t(WaterFlag::Flowmap);
			const bool local = technique && technique < uint32_t(WaterTechnique::Underwater);
			layout = local ? (flow ? LocalFlow : Local) : (flow ? Flow : Standard);
		} else
			return;

		auto* frame = *globals::game::perFrame;
		if (!frame || !state->sharedDataCB || !state->featureDataCB)
			return;
		ID3D11Buffer* shared[]{ state->sharedDataCB->CB(), state->featureDataCB->CB() };
		ID3D11Buffer* placementAndCamera[]{ constants->CB(), frame };
		context->HSSetConstantBuffers(kSharedSlot, 2, shared);
		context->DSSetConstantBuffers(kSharedSlot, 2, shared);
		context->HSSetConstantBuffers(kShoreSlot, 2, placementAndCamera);
		context->DSSetConstantBuffers(kShoreSlot, 2, placementAndCamera);
		context->HSSetShader(stages[layout].hull.get(), nullptr, 0);
		context->DSSetShader(stages[layout].domain.get(), nullptr, 0);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
		bound = true;
	}

	void IlluminationShore::End()
	{
		if (!std::exchange(bound, false))
			return;
		auto* context = globals::d3d::context;
		context->HSSetShader(nullptr, nullptr, 0);
		context->DSSetShader(nullptr, nullptr, 0);
		ID3D11Buffer* empty[2]{};
		context->HSSetConstantBuffers(kSharedSlot, 2, empty);
		context->DSSetConstantBuffers(kSharedSlot, 2, empty);
		context->HSSetConstantBuffers(kShoreSlot, 2, empty);
		context->DSSetConstantBuffers(kShoreSlot, 2, empty);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	}
}
