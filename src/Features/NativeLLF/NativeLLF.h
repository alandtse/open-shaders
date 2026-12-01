#pragma once

#include "Features/DX12/DX12Resources.h"
#include "NativeLightMetadataPolicy.h"
#include "NativeLightSpatialPolicy.h"
#include "Utils/ClusteredLightData.h"
#include "Utils/ParticleLightPipeline.h"
#include "Utils/PlacedLightIntensity.h"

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
		bool spot = false, projectionValid = false, prepared = false, flickers = false;
		float3 restPosition{};
	};

	/** @brief Immutable frame; both consumer arrays have identical ordering. */
	struct Frame
	{
		uint32_t frame = 0, cell = 0, particleCount = 0, preparedCount = 0;
		uintptr_t sceneIdentity = 0;
		uint32_t inputCount = 0, unifiedCount = 0, excludedCount = 0;
		uint64_t groupingPublications = 0;
		uint64_t backgroundGroupingPublications = 0;
		bool particleDetectionEnabled = false;
		std::vector<ClusteredLighting::LightData> raster;
		std::vector<Source> sources;
		std::array<RE::NiPoint3, 2> eyePositions{};
		std::unordered_map<const RE::NiNode*, uint8_t> roomIndices;
		// Original live emitter identities map to the final, paired inventory.
		std::unordered_map<uint64_t, uint32_t> sourceIndices;
	};

	/** @brief Native light authority. The LLF facade supplies the existing DX11 delivery ABI. */
	class Producer
	{
	public:
		/** @brief Select the native particle acquisition pipeline. */
		void InstallParticleInput();
		/** @brief Import current particle and placed-emitter controls. */
		void ConfigureInputs(const ParticleLighting::Settings& particles, const Util::PlacedLightSettings& placed);
		/** @brief Promote the native emitter queue for the next render frame. */
		void AdvanceParticleInput();
		uint32_t ParticleEmitterCount() const { return particleInput.EmitterCount(); }
		void ObserveLightCreation(RE::NiLight* light, const RE::TESObjectLIGH& authored);
		ClusteredLighting::LightData BuildLight(RE::BSLight* source, RE::NiLight* light);
		/** @brief Build the native light record for first-person or menu geometry. */
		ClusteredLighting::LightData BuildGeometryLight(RE::BSLight* source, RE::NiLight* light, bool inWorld, bool interior);
		static void ApplyParticleType(ClusteredLighting::LightData& value, const RE::NiAVObject& emitter);
		/** @brief Capture engine inputs and publish the authoritative inventory for this frame. */
		std::shared_ptr<const Frame> CaptureFrame(uint32_t frame);
		std::shared_ptr<const Frame> Get(uint32_t frame) const;
		std::shared_ptr<const Frame> GetLatest() const { return publication.load(std::memory_order_acquire); }
		/** @brief Evaluate a published point or spot emitter for the engine's gameplay light query. */
		std::optional<float> GetPointLuminance(const RE::NiLight* light, const RE::NiLight* reference, const RE::NiPoint3& target) const;
		/** @brief Add native emitters that have no direct engine luminance callback. */
		void AddSupplementalLuminance(const RE::ShadowSceneNode* node, const RE::NiLight* reference,
			const RE::NiPoint3& target, int& hits, float& luminance) const;
		void Reset();

	private:
		ParticleLighting::Pipeline particleInput;
		Util::PlacedLightIntensity placedIntensity;
		Util::PlacedLightSettings placedSettings;
		std::shared_ptr<const Frame> Collect(RE::ShadowSceneNode& node, uint32_t frame, uint32_t capacity);
		struct GroupingWork;
		std::shared_ptr<GroupingWork> groupingWorker;
		std::shared_ptr<const SpatialPolicy::Publication> spatial;
		void UpdateGrouping(SpatialPolicy::Signature signature, uint32_t interval);
		uint64_t groupingPublications = 0;
		uint64_t backgroundGroupingPublications = 0;
		struct StationaryGroup
		{
			uint32_t cell = 0, frame = 0;
			uint64_t members = 0;
			DX12::PreparedLight value;
		};
		std::unordered_map<uint64_t, StationaryGroup> stationaryGroups;
		ClusteredLighting::LightData BuildSceneLight(Frame& frame, RE::BSLight* source, bool portalStrict);
		void Consolidate(Frame& frame, uint32_t capacity);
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
	/** @brief Install the native authored-light and gameplay luminance hooks at boot. */
	void InstallEngineLightHooks();
	Producer& Get();
}
