#include "NativeLightRenderer.h"

#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Globals.h"
#include "GpuPass.h"
#include "NativeLLF.h"
#include "NativeLightingFeature.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/ClusteredLightGeometry.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace NativeLLF
{
	namespace
	{
		bool IsWorldGeometry()
		{
			const auto* smState = globals::game::smState;
			auto* accumulator = globals::game::currentAccumulator.get() ? *globals::game::currentAccumulator.get() : nullptr;
			return smState && accumulator && accumulator->GetRuntimeData().activeShadowSceneNode == smState->shadowSceneNode[0];
		}
	}

	LightingRenderer& GetRenderer()
	{
		static LightingRenderer renderer;
		return renderer;
	}

	void LightingRenderer::InstallHooks()
	{
		ClusteredLighting::InstallGeometryHooks({ [] { return globals::features::nativeLLF.loaded; },
			[](RE::BSRenderPass* pass) { GetRenderer().BeginGeometry(pass); },
			[](RE::BSRenderPass* pass) { GetRenderer().PopulateGeometry(pass); },
			[](RE::BSRenderPass* pass) { GetRenderer().EndGeometry(pass); } });
	}

	void LightingRenderer::SetupResources()
	{
		const auto desc = D3D11_BUFFER_DESC{
			sizeof(ClusteredLighting::LightData) * ClusteredLighting::kMaxLights, D3D11_USAGE_DYNAMIC,
			D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			sizeof(ClusteredLighting::LightData)
		};
		lightBuffer = std::make_unique<Buffer>(desc, nullptr, "NativeLLF::LightRecords");
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_UNKNOWN;
		view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		view.Buffer.NumElements = ClusteredLighting::kMaxLights;
		lightBuffer->CreateSRV(view);
		geometryBuffer = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<ClusteredLighting::StrictLightDataCB>(), "NativeLLF::GeometryLights");
	}

	void LightingRenderer::Reset()
	{
		ClusteredLighting::ResetGeometryValidation();
		geometryInventory.reset();
	}

	void LightingRenderer::PrepareClusters()
	{
		auto* graphics = globals::game::graphicsState;
		const auto* cell = Util::GetPlayerCell();
		if (!graphics || !cell || globals::features::dx12Resources.IsLoading() ||
			!globals::features::dx12Control.UsesNativeLLF() || !globals::state || globals::state->isMapMenuOpen)
			return;
		// Prepared world-space membership can advance before shadow maps or depth.
		// The prior immutable observation is safe to use without revisiting engine objects.
		const auto inventory = Get().GetLatest();
		if (inventory && inventory->cell == cell->GetFormID())
			clusters.Request(graphics->GetFrameCount(), inventory);
	}

	bool LightingRenderer::PublishLights(uint32_t frame)
	{
		auto& scene = globals::features::dx12NativeScene;
		const auto inventory = Get().CaptureFrame(frame);
		if (!inventory || !lightBuffer || inventory->raster.size() != inventory->sources.size())
			return false;
		const auto count = static_cast<uint32_t>(inventory->raster.size());
		if (!count)
			return false;

		// Request and acquire are independent: never queue a DX11 wait, never
		// bind a partially-built or incompatible grid. The unculled inventory
		// remains correct during a cold start or topology change.
		clusters.Request(frame, inventory);
		clusters.Acquire(frame, *inventory, common.ClusterSize);

		scene.BindNativeVisibility(frame);
		auto* context = globals::d3d::context;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(lightBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
			return false;

		auto* bytes = static_cast<std::byte*>(mapped.pData);
		for (uint32_t i = 0; i < count; ++i) {
			auto light = inventory->raster[i];
			light.nativeSourceIndex = i;
			light.nativeShadow = scene.NativeShadowSlot(frame, i);
			std::memcpy(bytes + sizeof(light) * i, &light, sizeof(light));
		}
		context->Unmap(lightBuffer->resource.get(), 0);

		common.ClusteredLightCount = count;
		publishedFrame = frame;
		return true;
	}

	std::array<ID3D11ShaderResourceView*, 3> LightingRenderer::GetClusterViews() const
	{
		auto* graphics = globals::game::graphicsState;
		if (!graphics || !lightBuffer || !common.ClusteredLightCount || graphics->GetFrameCount() != publishedFrame)
			return {};
		return { lightBuffer->srv.get(), clusters.Get(publishedFrame), nullptr };
	}

	void LightingRenderer::Prepass()
	{
		CS_GPU_PASS("NativeLLF::Prepass");
		auto* graphics = globals::game::graphicsState;
		const auto previous = common;
		common.ClusteredLightCount = 0;
		if (graphics)
			PublishLights(graphics->GetFrameCount());
		auto* focusMaps = Util::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS].depthSRV);
		D3D11_SHADER_RESOURCE_VIEW_DESC focusDesc{};
		if (focusMaps)
			focusMaps->GetDesc(&focusDesc);
		common.ShadowMapSlots = focusDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? focusDesc.Texture2DArray.ArraySize : 0;
		globals::d3d::context->PSSetShaderResources(103, 1, &focusMaps);
		if (previous.ShadowMapSlots != common.ShadowMapSlots || previous.ClusteredLightCount != common.ClusteredLightCount || previous.ClusterSize[0] != common.ClusterSize[0] ||
			previous.ClusterSize[1] != common.ClusterSize[1] || previous.ClusterSize[2] != common.ClusterSize[2])
			globals::state->UpdateFeatureData(globals::state->inWorld);
		auto views = GetClusterViews();
		globals::d3d::context->PSSetShaderResources(35, uint32_t(views.size()), views.data());
	}

	void LightingRenderer::ClearGeometryLights()
	{
		geometry.NumStrictLights = 0;
		geometry.ShadowBitMask = 0;
	}

	void LightingRenderer::BeginGeometry(RE::BSRenderPass* pass)
	{
		ClearGeometryLights();
		geometry.RoomIndex = -1;
		geometry.FirstPerson = 0;
		geometry.WorldEyePosition = {};
		geometryInventory.reset();
		if (!globals::shaderCache->IsEnabled() || !pass || !pass->geometry)
			return;

		auto* graphics = globals::game::graphicsState;
		geometryInventory = graphics ? Get().Get(graphics->GetFrameCount()) : nullptr;
		if (geometryInventory) {
			if (auto* room = ClusteredLighting::GetParentRoomNode(pass->geometry))
				if (const auto it = geometryInventory->roomIndices.find(room); it != geometryInventory->roomIndices.end())
					geometry.RoomIndex = it->second;
			worldEye = geometryInventory->eyePositions[0];
		} else {
			const auto eye = globals::game::frameBufferCached.GetCameraPosAdjust(0);
			worldEye = { eye.x, eye.y, eye.z };
		}
		if (IsWorldGeometry() && Util::IsFirstPersonPass()) {
			geometry.FirstPerson = 1;
			geometry.WorldEyePosition = { worldEye.x, worldEye.y, worldEye.z, 0.0f };
		}
	}

	void LightingRenderer::PopulateGeometry(RE::BSRenderPass* pass)
	{
		ClearGeometryLights();
		if (!pass || !pass->sceneLights)
			return;

		const bool inWorld = IsWorldGeometry();
		if (inWorld && !geometry.FirstPerson)
			return;

		const auto eye = inWorld ? worldEye : Util::GetEyePosition(0);
		const auto capacity = ClusteredLighting::kStrictLightCapacity;
		const auto count = pass->numLights ? std::min(uint32_t(pass->numLights - 1), capacity) : 0u;
		const bool interior = Util::IsInterior();
		const auto frame = globals::game::graphicsState ? globals::game::graphicsState->GetFrameCount() : UINT32_MAX;
		uint32_t collected[ClusteredLighting::kStrictLightCapacity]{};
		uint32_t collectedCount = 0;
#if defined(_MSC_VER)
		__try
#endif
		{
			for (uint32_t i = 1; i <= count; ++i) {
				auto* source = pass->sceneLights[i];
				auto* light = source ? source->light.get() : nullptr;
				if (!light)
					continue;

				if (inWorld && geometryInventory) {
					const auto entry = geometryInventory->sourceIndices.find(reinterpret_cast<uintptr_t>(light));
					if (entry != geometryInventory->sourceIndices.end()) {
						const auto index = entry->second;
						if (index >= geometryInventory->raster.size() ||
							std::find(collected, collected + collectedCount, index) != collected + collectedCount)
							continue;
						collected[collectedCount++] = index;
						auto value = geometryInventory->raster[index];
						value.nativeShadow = globals::features::dx12NativeScene.NativeShadowSlot(frame, index);
						geometry.StrictLights[geometry.NumStrictLights++] = value;
						continue;
					}
				}

				auto value = Get().BuildGeometryLight(source, light, inWorld, interior);
				const auto position = light->world.translate - eye;
				value.positionWS[0].data = { position.x, position.y, position.z };
				geometry.StrictLights[geometry.NumStrictLights++] = value;
			}
		}
#if defined(_MSC_VER)
		__except (1) {
			ClearGeometryLights();
		}
#endif
	}

	void LightingRenderer::EndGeometry(RE::BSRenderPass*)
	{
		if (!globals::shaderCache->IsEnabled() || !geometryBuffer)
			return;
		const bool hasLights = geometry.NumStrictLights != 0;
		const bool firstPerson = geometry.FirstPerson != 0;
		const bool newFrame = geometryFrame.IsNewFrame();
		if (newFrame || hasLights || lastHadLights || geometry.RoomIndex != lastRoom ||
			firstPerson != lastFirstPerson || (firstPerson && worldEye != lastWorldEye)) {
			geometryBuffer->Update(geometry);
			lastHadLights = hasLights;
			lastRoom = geometry.RoomIndex;
			lastFirstPerson = firstPerson;
			lastWorldEye = worldEye;
		}
		if (newFrame) {
			auto* buffer = geometryBuffer->CB();
			globals::d3d::context->PSSetConstantBuffers(3, 1, &buffer);
		}
	}
}
