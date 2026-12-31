#include "NativeLightRenderer.h"

#include "../../../package/Shaders/Common/DirectLightingABI.hlsli"
#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Features/DX12/NativeGeometryPolicy.h"
#include "Globals.h"
#include "GpuPass.h"
#include "NativeLLF.h"
#include "NativeLightDeliveryPolicy.h"
#include "NativeLightingFeature.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/ClusteredLightGeometry.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace NativeLLF
{
	namespace
	{
		bool IsSelectedInventory(uint32_t frame, const Frame* inventory)
		{
			return inventory && Get().Get(frame).get() == inventory;
		}
	}

	LightingRenderer& GetRenderer()
	{
		static LightingRenderer renderer;
		return renderer;
	}

	void LightingRenderer::InstallHooks()
	{
		ClusteredLighting::InstallGeometryHooks({ { .sessionActive = [] { return globals::features::dx12Control.UsesNativeLLF(); } },
			[](RE::BSRenderPass* pass) { GetRenderer().BeginGeometry(pass); },
			[](RE::BSRenderPass* pass) { GetRenderer().PopulateGeometry(pass); },
			[](RE::BSRenderPass* pass) { GetRenderer().EndGeometry(pass); } });
	}

	void LightingRenderer::SetupResources()
	{
		const auto desc = D3D11_BUFFER_DESC{
			sizeof(ClusteredLighting::NativeLightData) * ClusteredLighting::kMaxLights, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			sizeof(ClusteredLighting::NativeLightData)
		};
		lightBuffer = std::make_unique<Buffer>(desc, nullptr, "NativeLLF::LightRecords");
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_UNKNOWN;
		view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		view.Buffer.NumElements = ClusteredLighting::kMaxLights;
		lightBuffer->CreateSRV(view);
		constexpr UINT kClusterHeaderVectors = 3;
		const UINT metadataVectors = globals::features::dx12Control.ExecutesRaytracedIllumination() ?
			UINT(uploadedClusterMetadata.size() / 4u) : kClusterHeaderVectors;
		const D3D11_BUFFER_DESC metadataDesc{ UINT(sizeof(uint32_t) * 4u * metadataVectors), D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(uint32_t) * 4u };
		clusterMetadataBuffer = std::make_unique<Buffer>(metadataDesc, nullptr, "NativeLLF::ClusterConsumerMetadata");
		view.Buffer.NumElements = metadataVectors;
		clusterMetadataBuffer->CreateSRV(view);
		uploadedClusterMetadata = {};
		fire = {};
		gains.clear();
		uploadedRasterRevision = publishedInventoryRevision = 0;
		publishedFrame = UINT32_MAX;
		geometryBuffer = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<ClusteredLighting::NativeStrictLightDataCB>(), "NativeLLF::GeometryLights");
		uploadedGeometry.Reset();
		geometryFrame = {};
	}

	void LightingRenderer::Reset()
	{
		ClusteredLighting::ResetGeometryValidation();
		geometryInventory.reset();
		publishedLights.reset();
		uploadedGeometry.Reset();
		geometryFrame = {};
		visibilityAttemptFrame = UINT32_MAX;
	}

	void LightingRenderer::PrepareClusters()
	{
		auto* graphics = globals::game::graphicsState;
		const auto* cell = Util::GetPlayerCell();
		if (!graphics || !cell || globals::features::dx12Resources().IsLoading() ||
			!globals::features::dx12Control.UsesNativeLLF() || !globals::state || globals::state->isMapMenuOpen)
			return;
		const auto frame = graphics->GetFrameCount();
		clusters.Request(Get().AcquireFrame(frame, false));
	}

	void LightingRenderer::RecordFire(std::span<const DX12::FireSource> sources)
	{
		auto* graphics = globals::game::graphicsState;
		if (!graphics || graphics->GetFrameCount() != publishedFrame)
			return;
		const auto inventory = publishedLights ? DirectInventory(publishedFrame) : Get().Get(publishedFrame);
		if (inventory && inventory->revision == publishedInventoryRevision)
			fire.Record(sources, publishedFrame, inventory->scope, inventory->sceneIdentity);
	}

	std::shared_ptr<const Frame> LightingRenderer::DirectInventory(uint32_t frame) const
	{
		if (publishedFrame != frame || !publishedLights || publishedLights->revision != publishedInventoryRevision)
			return {};
		return publishedLights;
	}

	bool LightingRenderer::PublishLights(uint32_t frame)
	{
		const auto inventory = Get().AcquireFrame(frame);
		if (!inventory || !lightBuffer || !clusterMetadataBuffer || inventory->raster.size() != inventory->sources.size())
			return false;
		const auto count = static_cast<uint32_t>(inventory->raster.size());
		if (!count) {
			if (globals::features::dx12Control.ExecutesRaytracedIllumination()) {
				publishedLights = inventory;
				publishedFrame = frame;
				publishedInventoryRevision = inventory->revision;
			}
			return false;
		}

		if (clusters.Acquire(frame, *inventory, common.ClusterSize)) {
			const auto metadata = clusters.GetConsumerMetadata(frame);
			if (metadata != uploadedClusterMetadata) {
				globals::d3d::context->UpdateSubresource(clusterMetadataBuffer->resource.get(), 0, nullptr, metadata.data(), 0, 0);
				uploadedClusterMetadata = metadata;
			}
		}

		DeliveryPolicy::DirtyRange upload{ 0, 0, true };
		if (uploadedRasterRevision != inventory->rasterRevision)
			upload = DeliveryPolicy::UploadRange(uploadedRasterRevision, inventory->previousRasterRevision, count,
				{ inventory->dirtyBegin, inventory->dirtyEnd, false });
		if (upload.last > count || upload.first > upload.last)
			return false;

		const bool flicker = globals::features::dx12Control.ExecutesRaytracedIllumination() &&
		                     fire.Begin(frame, inventory->scope, inventory->sceneIdentity, globals::state->timer);
		if (flicker || !gains.empty()) {
			gains.resize(count, 1.0f);
			upload = DeliveryPolicy::UpdateGains(upload, gains, [&](uint32_t index) {
				if (!flicker || inventory->sources[index].light.nativeSpot.w == DX12Native::kDirectGlowCone)
					return 1.0f;
				const auto& source = inventory->sources[index];
				return fire.Gain(source.light.position, source.light.color, source.spot,
					source.flickers || source.carried || !source.particleSources.empty(),
					source.light.runtimeIdentity ? source.light.runtimeIdentity : source.light.referenceID);
			});
			if (!flicker)
				gains.clear();
		}
		if (upload.first < upload.last) {
			const auto* data = inventory->raster.data() + upload.first;
			if (flicker) {
				litRecords.assign(data, data + (upload.last - upload.first));
				for (uint32_t i = upload.first; i < upload.last; ++i)
					litRecords[i - upload.first].fade *= gains[i];
				data = litRecords.data();
			}
			constexpr UINT stride = sizeof(ClusteredLighting::NativeLightData);
			const D3D11_BOX range{ upload.first * stride, 0, 0, upload.last * stride, 1, 1 };
			globals::d3d::context->UpdateSubresource(lightBuffer->resource.get(), 0, &range, data, 0, 0);
		}
		uploadedRasterRevision = inventory->rasterRevision;
		publishedInventoryRevision = inventory->revision;
		if (globals::features::dx12Control.ExecutesRaytracedIllumination())
			publishedLights = inventory;

		common.ClusteredLightCount = count;
		publishedFrame = frame;
		return true;
	}

	std::array<ID3D11ShaderResourceView*, 3> LightingRenderer::GetClusterViews() const
	{
		auto* graphics = globals::game::graphicsState;
		if (!graphics || !lightBuffer || !common.ClusteredLightCount || graphics->GetFrameCount() != publishedFrame)
			return {};
		const auto inventory = publishedLights ? DirectInventory(publishedFrame) : Get().Get(publishedFrame);
		if (!inventory || inventory->revision != publishedInventoryRevision)
			return {};
		auto* clusterView = clusters.Get(publishedFrame);
		return { lightBuffer->srv.get(), clusterView, clusterView && clusterMetadataBuffer ? clusterMetadataBuffer->srv.get() : nullptr };
	}

	void LightingRenderer::Prepass()
	{
		CS_GPU_PASS("NativeLLF::Prepass");
		for (uint32_t eyeIndex = 0; eyeIndex < Util::EyeCount(); ++eyeIndex) {
			const auto eye = globals::game::frameBufferCached.GetCameraPosAdjust(eyeIndex);
			worldEye[eyeIndex] = { eye.x, eye.y, eye.z };
		}
		auto* graphics = globals::game::graphicsState;
		const auto previous = common;
		const auto& control = globals::features::dx12Control;
		if (control.ExecutesRaytracedIllumination())
			SetIllumination(common, control.GetIlluminationSettings());
		else
			common.IlluminationScale = 0;
		common.ClusteredLightCount = 0;
		std::fill_n(common.ClusterSize, 4, 0u);
		publishedInventoryRevision = 0;
		if (control.ExecutesRaytracedIllumination())
			publishedLights.reset();
		if (graphics)
			PublishLights(graphics->GetFrameCount());
		auto* focusMaps = control.ExecutesRaytracedIllumination() && control.ReplacesShadowMaps() ? nullptr :
			Util::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS].depthSRV);
		D3D11_SHADER_RESOURCE_VIEW_DESC focusDesc{};
		if (focusMaps)
			focusMaps->GetDesc(&focusDesc);
		common.ShadowMapSlots = focusDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? focusDesc.Texture2DArray.ArraySize : 0;
		globals::d3d::context->PSSetShaderResources(103, 1, &focusMaps);
		if (previous != common)
			globals::state->UpdateFeatureData(globals::state->inWorld);
		auto views = GetClusterViews();
		globals::d3d::context->PSSetShaderResources(35, uint32_t(views.size()), views.data());
	}

	void LightingRenderer::BeginGeometry(RE::BSRenderPass* pass)
	{
		globals::features::dx12Control.UpdateIlluminationMaterial(pass);
		ClusteredLighting::ClearStrictLightData(geometry, true);
		geometryInventory.reset();
		if (!globals::shaderCache->IsEnabled() || !pass || !pass->geometry)
			return;

		auto* graphics = globals::game::graphicsState;
		const auto frame = graphics ? graphics->GetFrameCount() : UINT32_MAX;
		if (graphics)
			geometryInventory = publishedLights && frame == publishedFrame ? publishedLights : Get().Get(frame);
		if (geometryInventory)
			geometry.RoomIndex = ClusteredLighting::ResolveRoomIndex(pass->geometry, geometryInventory->roomIndices);
		const bool worldGeometry = ClusteredLighting::IsWorldGeometry();
		if (worldGeometry && !globals::game::isVR && Util::IsFirstPersonPass()) {
			geometry.FirstPerson = 1;
			geometry.WorldEyePosition = float4{ worldEye[0].x, worldEye[0].y, worldEye[0].z, 0.0f };
		}
		if (frame != UINT32_MAX && visibilityAttemptFrame != frame && worldGeometry && !geometry.FirstPerson &&
			((frame == publishedFrame && geometryInventory && geometryInventory->revision == publishedInventoryRevision) ||
				(!common.ClusteredLightCount && globals::features::dx12Control.WantsDirectLighting()))) {
			const bool reflection = globals::state && (globals::state->permutationData.ExtraShaderDescriptor &
														  static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections));
			if (!reflection) {
				const auto* property = pass->geometry->GetGeometryRuntimeData().shaderProperty.get();
				if (DX12Native::IsLightingProperty(property, true)) {
					if (!globals::features::dx12Control.ExecutesRaytracedIllumination())
						visibilityAttemptFrame = frame;
					if (globals::features::dx12NativeScene().BindNativeVisibility(frame, true))
						visibilityAttemptFrame = frame;
				}
			}
		}
	}

	void LightingRenderer::PopulateGeometry(RE::BSRenderPass* pass)
	{
		ClusteredLighting::ClearStrictLightData(geometry, false);
		if (!pass || !pass->sceneLights || pass->numLights <= 1)
			return;

		const bool inWorld = ClusteredLighting::IsWorldGeometry();
		if (inWorld && !geometry.FirstPerson)
			return;

		const auto eyeFor = [&](uint32_t eyeIndex) { return inWorld ? worldEye[eyeIndex] : Util::GetEyePosition(int(eyeIndex)); };
		const auto capacity = ClusteredLighting::kStrictLightCapacity;
		const auto count = std::min(uint32_t(pass->numLights - 1), capacity);
		const bool interior = Util::IsInterior();
		const auto frame = globals::game::graphicsState ? globals::game::graphicsState->GetFrameCount() : UINT32_MAX;
		const bool shadowInventoryMatches = inWorld && IsSelectedInventory(frame, geometryInventory.get());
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
						value.fade *= EmissionGain(frame, geometryInventory->revision, index);
						for (uint32_t eyeIndex = 0; eyeIndex < Util::EyeCount(); ++eyeIndex) {
							const auto eye = eyeFor(eyeIndex);
							value.positionWS[eyeIndex].data -= float3{ eye.x, eye.y, eye.z };
						}
						value.nativeShadow = shadowInventoryMatches ?
						                         globals::features::dx12NativeScene().NativeShadowSlot(frame, index, geometryInventory.get()) :
						                         DX12Native::kNoLightShadow;
						geometry.StrictLights[geometry.NumStrictLights++] = value;
						continue;
					}
				}

				auto value = Get().BuildGeometryLight(source, light, inWorld, interior);
				for (uint32_t eyeIndex = 0; eyeIndex < Util::EyeCount(); ++eyeIndex) {
					const auto position = light->world.translate - eyeFor(eyeIndex);
					value.positionWS[eyeIndex].data = float3{ position.x, position.y, position.z };
				}
				geometry.StrictLights[geometry.NumStrictLights++] = value;
			}
		}
#if defined(_MSC_VER)
		__except (1) {
			ClusteredLighting::ClearStrictLightData(geometry, false);
		}
#endif
	}

	void LightingRenderer::EndGeometry(RE::BSRenderPass*)
	{
		if (!globals::shaderCache->IsEnabled() || !geometryBuffer)
			return;
		const bool newFrame = geometryFrame.IsNewFrame();
		const auto activeBytes = sizeof(geometry) - sizeof(geometry.StrictLights) +
		                         size_t(geometry.NumStrictLights) * sizeof(ClusteredLighting::NativeLightData);
		if (newFrame || uploadedGeometry.DiffersPrefix(geometry, activeBytes)) {
			geometryBuffer->Update(geometry);
			uploadedGeometry.Record(geometry);
		}
		if (newFrame) {
			auto* buffer = geometryBuffer->CB();
			globals::d3d::context->PSSetConstantBuffers(3, 1, &buffer);
		}
	}
}
