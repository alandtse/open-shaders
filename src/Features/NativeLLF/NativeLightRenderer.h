#pragma once

#include "Buffer.h"
#include "Features/DX12/DX12NativeClusters.h"
#include "Utils/ClusteredLightData.h"
#include "Utils/Game.h"

#include <array>
#include <memory>

namespace NativeLLF
{
	struct Frame;

	/** @brief Owns native clustered-light delivery and per-geometry scene lighting. */
	class LightingRenderer
	{
	public:
		void InstallHooks();
		void SetupResources();
		void Prepass();
		void PrepareClusters();
		void Reset();
		void ResetClusterPublication() { clusters.Reset(); }
		DX12Native::ClusterResource GetClusterResource(uint32_t frame) const { return clusters.GetResource(frame); }
		DX12Native::ClusterResource GetCompletedClusterResource(const Frame& inventory) const { return clusters.GetCompletedResource(inventory); }
		json GetClusterStatus() const { return clusters.GetStatus(); }
		void ConfigureDirectionalHair(bool enabled) { common.SunLitHair = enabled; }
		bool SunLitHairEnabled() const { return common.SunLitHair != 0; }

		ClusteredLighting::PerFrame GetCommonBufferData() const { return common; }
		std::array<ID3D11ShaderResourceView*, 3> GetClusterViews() const;

	private:
		void BeginGeometry(RE::BSRenderPass* pass);
		void PopulateGeometry(RE::BSRenderPass* pass);
		void EndGeometry(RE::BSRenderPass* pass);
		bool PublishLights(uint32_t frame);
		void ClearGeometryLights();

		DX12Native::NativeClusters clusters;
		std::unique_ptr<Buffer> lightBuffer;
		std::unique_ptr<ConstantBuffer> geometryBuffer;
		ClusteredLighting::PerFrame common{ .SunLitHair = 1u };
		ClusteredLighting::StrictLightDataCB geometry{};
		Util::FrameChecker geometryFrame;
		std::shared_ptr<const Frame> geometryInventory;
		RE::NiPoint3 worldEye{};
		RE::NiPoint3 lastWorldEye{};
		int lastRoom = -1;
		bool lastHadLights = false;
		bool lastFirstPerson = false;
		uint32_t publishedFrame = UINT32_MAX, visibilityAttemptFrame = UINT32_MAX;
		uint64_t uploadedRasterRevision = 0;
		uint64_t publishedInventoryRevision = 0;
	};

	LightingRenderer& GetRenderer();
}
