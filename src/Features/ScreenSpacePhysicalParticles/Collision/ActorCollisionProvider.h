#pragma once
#include "../../../../features/Screen Space Physical Particles/Shaders/ScreenSpacePhysicalParticles/Core/Collision/ActorCollisionLimits.hlsli"
#include "Buffer.h"
#include "Features/ScreenSpacePhysicalParticles/Actors/ActorCoatings.h"
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <vector>

namespace ScreenSpacePhysicalParticles
{
	class ActorCollisionProvider final
	{
	public:
		static constexpr std::uint32_t kMaximumActors = SSPP_ACTOR_COLLISION_ACTORS;
		static constexpr std::uint32_t kVolumesPerActor = SSPP_ACTOR_CAPSULES;
		static constexpr std::uint32_t kResidentActors = SSPP_RESIDENT_ACTORS;
		struct alignas(16) CapsuleGPU
		{
			float3 pointA{};
			float radius{};
			float3 pointB{};
			float inverseDelta{};
			float3 previousA{};
			float forwardX{};
			float3 previousB{};
			float forwardY{};
			float4 frameReference{};
		};
		struct alignas(16) ActorGPU
		{
			float3 minimum{};
			std::uint32_t identity{};
			float3 maximum{};
			std::uint32_t capsuleCount{};
			std::array<CapsuleGPU, kVolumesPerActor> capsules{};
		};
		static_assert(sizeof(CapsuleGPU) == 80);
		static_assert(sizeof(ActorGPU) == 32 + 80 * kVolumesPerActor);
		/// Actor selection settings copied for the game-thread sampler.
		struct SelectionLimits
		{
			int residentActors{};
			int collidingActors{};
			float residentRadius{};
			float collisionRadius{};
		};
		static ActorCollisionProvider& GetSingleton() noexcept;
		/** @brief Hooks the game update so actor capsules are captured on the game thread. */
		void InstallGameUpdateHook();
		/// Publishes the current settings from the render thread before PrepareRenderFrame.
		void PublishSelectionLimits(const SelectionLimits& a_limits) noexcept { selectionLimits.store(a_limits, std::memory_order_release); }
		/**
		 * @brief Uploads the newest game-thread snapshot, or clears sampling when a_required is false.
		 * @param a_colliding True while particles collide with actors; paint alone is sampled less often.
		 */
		void PrepareRenderFrame(bool a_required, bool a_colliding);
		/** @brief Creates the actor capsule buffer. */
		void SetupResources();
		/** @brief Requests a reset of the sampler and its published snapshot. */
		void Reset() noexcept;
		/** @brief Diagnostic dump of the captured capsules and their source geometry. */
		nlohmann::json Inspect() const;
		/** @brief True once the actor capsule buffer and its view exist. */
		bool Ready() const noexcept { return actorBuffer && actorBuffer->srv; }
		/** @brief Borrowed actor capsule buffer view, or null before setup. */
		ID3D11ShaderResourceView* SRV() const noexcept { return actorBuffer ? actorBuffer->srv.get() : nullptr; }
		/** @brief Number of actors in the current published frame. */
		std::uint32_t Count() const noexcept { return count; }

	private:
		enum class SlotState : std::uint8_t
		{
			kEmpty,
			kWriting,
			kReady,
			kReading
		};
		struct Snapshot
		{
			std::array<ActorGPU, kMaximumActors> actors{};
			std::vector<ActorCoatings::Pose> surfaces;
			std::vector<ActorCoatings::Resident> residents;
			std::uint32_t count{}, generation{};
			std::uint64_t sequence{};
		};
		struct SnapshotSlot
		{
			std::atomic<SlotState> state{ SlotState::kEmpty };
			Snapshot snapshot{};
		};
		struct History
		{
			struct ReferenceMesh
			{
				RE::NiPointer<RE::BSGeometry> geometry;
				RE::NiPointer<RE::NiSkinInstance> skin;
				RE::NiPointer<RE::NiSkinData> data;
				std::shared_ptr<const ActorReferencePose> reference;
			};
			struct BoneCapsule
			{
				RE::NiPointer<RE::NiAVObject> bone;
				RE::NiPointer<RE::NiAVObject> endBone;
				RE::NiPoint3 a{}, b{}, reference{ 1, 0, 0 };
				float radius{};
			};
			RE::ActorHandle handle;
			RE::NiPointer<RE::NiAVObject> root;
			ActorGPU actor{};
			std::vector<BoneCapsule> bones;
			std::shared_ptr<const std::string> skeleton;
			std::vector<ReferenceMesh> referenceMeshes;
			std::uint32_t nativeCapsules{};
			std::uint32_t approximatedShapes{};
		};
		/** @brief A copy of the sampler state an inspection reads without racing the game thread. */
		struct InspectionData
		{
			std::array<History, kMaximumActors> history{};
			std::array<double, 512> preparationSamples{};
			double preparationMs{};
			std::uint32_t preparationSampleCount{};
		};
		struct MainUpdateCaptureHook
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};
		ActorCollisionProvider() = default;
		void ApplyPendingReset() noexcept;
		void CaptureGameThreadSnapshot();
		void CacheSkeleton(History& history);
		void PrepareReferencePoses(History& history, std::span<ActorCoatings::Pose> poses);
		void PublishGameThreadSnapshot(Snapshot&& a_snapshot) noexcept;
		bool ConsumeLatestSnapshot(Snapshot& a_snapshot) noexcept;
		void UploadSnapshot(Snapshot&& a_snapshot);
		void UploadActors();
		std::array<ActorGPU, kMaximumActors> actors{};
		std::unique_ptr<Buffer> actorBuffer;
		std::uint32_t count{};
		std::array<SnapshotSlot, 3> snapshotSlots{};
		std::atomic_bool resetPending{}, samplingRequired{}, collisionRequired{};
		std::atomic<SelectionLimits> selectionLimits{};
		std::atomic<std::uint32_t> samplingGeneration{};
		std::uint64_t nextSequence{};
		std::uint32_t historyGeneration{};
		double lastSampleSeconds{};
		bool sampleSkipped{};
		std::array<RE::ActorHandle, kResidentActors> residentHandles{};
		std::array<History, kMaximumActors> history{};  // Game thread only; retains roots until the next sample.
		double preparationMs{};
		std::array<double, 512> preparationSamples{};
		std::uint32_t preparationSampleCount{}, preparationSampleIndex{};
		mutable std::mutex inspectionMutex;
		bool hookInstalled{};
	};
	struct ActorReferencePose
	{
		ActorCollisionProvider::ActorGPU actor{};
		std::shared_ptr<const std::string> key;
	};
}
