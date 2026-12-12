#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "Buffer.h"
#include "Features/DX12/DX12NativeClusters.h"
#include "Utils/ClusteredLightData.h"
#include "Utils/Game.h"
#include "Utils/LastUpload.h"

#include <array>
#include <memory>

namespace NativeLLF
{
	struct Frame;

	// Owns native clustered-light delivery and per-geometry scene lighting.
	class LightingRenderer
	{
	public:
		void InstallHooks();
		void SetupResources();
		void Prepass();
		void PrepareClusters();
		void Reset();
		void ResetClusterPublication() { clusters.Reset(); }
		DX12Native::ClusterResource GetCompletedClusterResource(const Frame& inventory) const { return clusters.GetCompletedResource(inventory); }
		json GetClusterStatus() const { return clusters.GetStatus(); }
		bool SunLitHairEnabled() const { return common.SunLitHair != 0; }

		ClusteredLighting::PerFrame GetCommonBufferData() const { return common; }
		std::array<ID3D11ShaderResourceView*, 3> GetClusterViews() const;

	private:
		void BeginGeometry(RE::BSRenderPass* pass);
		void PopulateGeometry(RE::BSRenderPass* pass);
		void EndGeometry(RE::BSRenderPass* pass);
		bool PublishLights(uint32_t frame);

		ClusteredLighting::PerFrame common{ .SunLitHair = 1u, .NativeShadowReach = DX12Native::kNativeSurfaceShadowReach, .NativeShadowFade = DX12Native::kRayTracedFade };
		ClusteredLighting::StrictLightDataCB geometry{};
		Util::LastUpload<ClusteredLighting::StrictLightDataCB> uploadedGeometry;
		DX12Native::NativeClusters clusters;
		std::unique_ptr<Buffer> lightBuffer, clusterMetadataBuffer;
		std::unique_ptr<ConstantBuffer> geometryBuffer;
		std::shared_ptr<const Frame> geometryInventory;
		uint64_t uploadedRasterRevision = 0;
		uint64_t publishedInventoryRevision = 0;
		std::array<uint32_t, 12> uploadedClusterMetadata{};
		RE::NiPoint3 worldEye{};
		Util::FrameChecker geometryFrame;
		uint32_t publishedFrame = UINT32_MAX, visibilityAttemptFrame = UINT32_MAX;
		[[maybe_unused]] uint64_t alignmentPadding = 0;  // Complete the renderer's 16-byte alignment without implicit tail padding.
	};

	LightingRenderer& GetRenderer();
}
