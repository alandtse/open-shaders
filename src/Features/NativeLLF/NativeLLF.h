#pragma once

#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
#include "Features/DX12/DX12Resources.h"
#include "Features/DX12/NativeWorldClusterPolicy.h"
#include "NativeLightMetadataPolicy.h"
#include "NativeLightSpatialPolicy.h"
#include "RE/B/BSPointerHandle.h"
#include "Utils/ClusteredLightData.h"
#include "Utils/ParticleLightPipeline.h"
#include "Utils/PlacedLightIntensity.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace NativeLLF
{
	// World-space emitter and the metadata needed to evaluate its shadow.
	struct Source
	{
		DX12::PreparedLight light;
		bool spot = false, projectionValid = false, prepared = false, flickers = false, carried = false;
		float3 restPosition{};
		bool authoredShadowCaster = false;
		bool proximityShadowCaster = false;
		bool activeGridShadowCaster = false;
		// Observation-local emitter ordinals, not individual particle samples.
		std::vector<uint32_t> particleSources;
	};

	// Reuse compatible scene membership, prepared emitters first.
	struct ClusterMembership
	{
		std::array<std::shared_ptr<const DX12::Tile>, DX12::kGridCapacity> resident{};
		std::array<std::shared_ptr<const DX12::Tile>, DX12::kPredictiveCapacity> predictive{};
		std::vector<DX12Native::WorldClusters::Sphere> envelopes;
		uint32_t preparedCount = 0;
		uint32_t scope = 0, cell = 0;
		uintptr_t sceneIdentity = 0;
		uint64_t contextEpoch = 0;
	};

	// Gameplay keeps only excluded records and maps the original grouped order to shared visual or excluded slots.
	struct GameplayInventory
	{
		struct Slot
		{
			uint32_t index = 0;
			bool excluded = false;
		};
		std::vector<Slot> slots;
		std::vector<Source> sources;
		std::vector<ClusteredLighting::LightData> raster;
		std::unordered_map<uint64_t, uint32_t> sourceIndices;
	};

	// Immutable frame; both visual consumer arrays have identical ordering.
	struct Frame
	{
		uint32_t frame = 0, cell = 0, scope = 0, particleCount = 0, preparedCount = 0;
		uint64_t revision = 0, rasterRevision = 0, previousRasterRevision = 0;
		uint64_t contextEpoch = 0, settingsRevision = 0;
		uint32_t dirtyBegin = 0, dirtyEnd = 0;
		uint32_t reusedInputs = 0, changedInputs = 0;
		DX12Native::NativeLightSettings settings;
		bool rtShadowsOverdrive = false;
		uintptr_t sceneIdentity = 0;
		uint32_t inputCount = 0, unifiedCount = 0, excludedCount = 0;
		uint32_t workloadStage = 0, adaptiveEligible = 0, adaptiveExcluded = 0;
		std::shared_ptr<const GameplayInventory> gameplay;
		std::unordered_set<uint32_t> adaptiveExcludedPrepared;
		uint64_t groupingPublications = 0;
		uint64_t backgroundGroupingPublications = 0;
		bool particleDetectionEnabled = false;
		std::vector<ClusteredLighting::LightData> raster;
		std::vector<Source> sources;
		std::vector<DX12::PreparedLight> nativeLights;
		// Compact surface indices refer to the full lighting inventory.
		std::vector<DX12::PreparedLight> shadowLights;
		std::vector<DX12Native::PackedNativeLight> shadowEmitters;
		std::array<std::array<uint32_t, 2>, DX12Native::kClusterLightLimit / 32u> shadowSourceWords{};
		bool shadowClusterMappingValid = false;
		uint32_t authoredShadowCount = 0, inheritedShadowCount = 0, promotedShadowCount = 0, overflowCount = 0;
		uint32_t preparedShadowCount = 0, invalidShadowProjectionCount = 0;
		std::shared_ptr<const ClusterMembership> clusterMembership;
		std::unordered_map<const RE::NiNode*, uint8_t> roomIndices;
		// Original live emitter identities map to the final, paired inventory.
		std::unordered_map<uint64_t, uint32_t> sourceIndices;
	};

	// Native light authority. The LLF facade supplies the existing DX11 delivery ABI.
	class Producer
	{
	public:
		// Select the native particle acquisition pipeline.
		void InstallParticleInput();
		// Import current particle and placed-emitter controls.
		void ConfigureInputs(const ParticleLighting::Settings& particles, const Util::PlacedLightSettings& placed);
		// Promote the native emitter queue for the next render frame.
		void AdvanceParticleInput();
		void ObserveLightCreation(RE::NiLight* light, const RE::TESObjectLIGH& authored);
		ClusteredLighting::LightData BuildLight(RE::BSLight* source, RE::NiLight* light);
		// Build the native light record for first-person or menu geometry.
		ClusteredLighting::LightData BuildGeometryLight(RE::BSLight* source, RE::NiLight* light, bool inWorld, bool interior);
		// Engine-owned observation only. The native pool produces the inventory.
		void ObserveFrame(uint32_t frame);
		// Immutable selection for all consumers of this render frame.
		std::shared_ptr<const Frame> AcquireFrame(uint32_t frame, bool pinMissing = true);
		std::shared_ptr<const Frame> Get(uint32_t frame) const;
		std::shared_ptr<const Frame> GetLatest() const;
		// Evaluate a published point or spot emitter for the engine's gameplay light query.
		std::optional<float> GetPointLuminance(const RE::NiLight* light, const RE::NiLight* reference, const RE::NiPoint3& target) const;
		// Add native emitters that have no direct engine luminance callback.
		void AddSupplementalLuminance(const RE::ShadowSceneNode* node, const RE::NiLight* reference,
			const RE::NiPoint3& target, int& hits, float& luminance) const;
		void Reset();

	private:
		ParticleLighting::Pipeline particleInput;
		Util::PlacedLightIntensity placedIntensity;
		Util::PlacedLightSettings placedSettings;
		std::atomic<uint64_t> inputSettingsRevision{ 1 };
		struct LightInput;
		struct Observation;
		struct AsyncState;
		struct Work;
		LightInput ObserveLight(RE::BSLight* source, RE::NiLight* light, const std::optional<Policy::AuthoredLight>& authored);
		static ClusteredLighting::LightData EvaluateLight(const LightInput& input);
		std::shared_ptr<Observation> Observe(RE::ShadowSceneNode& node, uint32_t frame, uint32_t cell,
			uint32_t scope, const std::shared_ptr<const DX12::Grid>& grid);
		void InvalidateInventory();
		std::atomic<std::shared_ptr<AsyncState>> async;
		// Only the render owner touches this selection; gameplay callbacks use the atomic latest completed publication instead.
		std::shared_ptr<const Frame> selected;
		uint32_t selectedFrame = UINT32_MAX;
		uint32_t observedFrame = UINT32_MAX;
		std::shared_ptr<const DX12::Grid> observedGrid;
		std::shared_ptr<const Observation> previousObservation;
		std::vector<DX12::PreparedLight> preparedCandidates;
		std::unordered_map<uint32_t, RE::ObjectRefHandle> preparedHandles;
		struct MetadataEntry
		{
			RE::NiPointer<RE::NiLight> identity;
			Policy::AuthoredLight authored;
			uint32_t lastSeen = 0;
		};
		void CacheMetadata(RE::NiLight* light, const Policy::AuthoredLight& authored);
		std::optional<Policy::AuthoredLight> FindMetadata(RE::NiLight* light, std::optional<const RE::TESObjectLIGH*> authoredBaseHint = std::nullopt);
		std::mutex metadataMutex;
		std::unordered_map<const RE::NiLight*, MetadataEntry> metadata;
		uint32_t metadataFrame = 0;
	};
	// Install the native authored-light and gameplay luminance hooks at boot.
	void InstallEngineLightHooks();
	Producer& Get();
	json InventoryStatus(const Frame& inventory);
}
