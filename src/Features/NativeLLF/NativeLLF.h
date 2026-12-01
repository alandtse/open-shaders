#pragma once

#include "Features/DX12/DX12Resources.h"
#include "Features/LightLimitFix.h"
#include "NativeLightMetadataPolicy.h"
#include "NativeLightSpatialPolicy.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace NativeLLF
{
	/** @brief World-space emitter and the metadata needed to evaluate its shadow. */
	struct Source
	{
		DX12::PreparedLight light;
		std::array<float, 16> worldToSpot{};
		bool authoredShadow = false, spot = false, projectionValid = false, prepared = false, flickers = false;
		float3 restPosition{};
	};

	/** @brief Immutable frame; both consumer arrays have identical ordering. */
	struct Frame
	{
		uint32_t frame = 0, cell = 0, particleCount = 0, preparedCount = 0;
		uint32_t inputCount = 0, unifiedCount = 0, excludedCount = 0;
		uint64_t groupingPublications = 0;
		std::vector<LightLimitFix::LightData> raster;
		std::vector<Source> sources;
		// Original live emitter identities map to the final, paired inventory.
		std::unordered_map<uint64_t, uint32_t> sourceIndices;
	};

	/** @brief Native light authority. The LLF facade supplies the existing DX11 delivery ABI. */
	class Producer
	{
	public:
		void ObserveLightCreation(RE::NiLight* light, const RE::TESObjectLIGH& authored);
		LightLimitFix::LightData BuildLight(RE::BSLight* source, RE::NiLight* light);
		void ApplyParticleType(LightLimitFix::LightData& value, const RE::NiAVObject& emitter) const;
		std::shared_ptr<const Frame> Collect(LightLimitFix& transport, RE::ShadowSceneNode& node, uint32_t frame, uint32_t capacity);
		std::shared_ptr<const Frame> Get(uint32_t frame) const;
		std::shared_ptr<const Frame> GetLatest() const { return publication.load(std::memory_order_acquire); }
		void Reset();
	private:
		std::optional<SpatialPolicy::Publication> spatial;
		uint64_t groupingPublications = 0;
		struct StationaryGroup
		{
			uint32_t cell = 0, frame = 0;
			uint64_t members = 0;
			DX12::PreparedLight value;
		};
		std::unordered_map<uint64_t, StationaryGroup> stationaryGroups;
		void Consolidate(Frame& frame, LightLimitFix& transport, uint32_t capacity);
		struct MetadataEntry
		{
			RE::NiPointer<RE::NiLight> identity;
			Policy::AuthoredLight authored;
			uint32_t lastSeen = 0;
		};
		std::optional<Policy::AuthoredLight> FindMetadata(RE::NiLight* light);
		std::mutex metadataMutex;
		std::unordered_map<const RE::NiLight*, MetadataEntry> metadata;
		uint32_t metadataFrame = 0;
		std::atomic<std::shared_ptr<const Frame>> publication;
	};
	Producer& Get();
}
