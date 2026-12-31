#pragma once

#include "DX12Resources.h"
#include "HeldGeometryPolicy.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace DX12Native
{
	/** @brief Borrowed rigid geometry arrays valid only during a capture callback. */
	struct RuntimeGeometryCandidate
	{
		std::string referenceKey, shapeName;
		std::array<float, 12> transform{};
		const uint8_t* vertices = nullptr;
		const uint16_t* indices = nullptr;
		uint32_t stride = 0, vertexCount = 0, triangleCount = 0;
		bool primaryReceiver = true, shadowCaster = true;
		uint64_t objectIdentity = 0;
		std::optional<HeldGeometryKey> heldKey;
		uintptr_t parentIdentity = 0, propertyIdentity = 0;
		DX12::ReferencePlacement source;
		const RE::BSGeometry* illuminationGeometry = nullptr;
	};

	/** @brief Captures observed rigid geometry on the CPU and publishes it asynchronously. */
	class RuntimeGeometryCapture
	{
	public:
		/** @brief Creates an idle runtime geometry capture. */
		RuntimeGeometryCapture();
		/** @brief Waits for outstanding capture work and releases resources. */
		~RuntimeGeometryCapture();
		/** @brief Disables copying a capture. */
		RuntimeGeometryCapture(const RuntimeGeometryCapture&) = delete;
		/** @brief Disables assigning a capture. */
		RuntimeGeometryCapture& operator=(const RuntimeGeometryCapture&) = delete;

		/** @brief Records one observed candidate for conversion against the active grid. */
		void Observe(const RuntimeGeometryCandidate& candidate, uint32_t frame,
			const std::shared_ptr<const DX12::Grid>& grid);
		/** @brief Reports whether a shape with this key is already held under the grid. */
		[[nodiscard]] bool Holds(const HeldGeometryKey& heldKey, const DX12::Grid& grid) const;
		/** @brief Applies completed capture work. */
		void Flush();
		/** @brief Forgets a tracked object so a future observation captures it again. */
		void Reject(uintptr_t object);
		/** @brief Invalidates captured and pending work for the exact snapshots removed by the grid. */
		void RejectPlacements(std::span<const DX12::ReferencePlacement> stale);
		/** @brief Clears all captured geometry and pending work. */
		void Reset();

	private:
		struct CopyStreams
		{
			std::vector<uint8_t> vertices;
			std::vector<uint16_t> indices;
		};
		struct Packet : CopyStreams
		{
			uint64_t identity = 0, runtimeObjectKey = 0, generation = 0, objectKey = 0;
			DX12::CasterSource casterSource;
			bool primaryReceiver = true, shadowCaster = true;
			DX12::SubcellKey sourceCenter{};
			std::array<float, 12> transform{};
			uint32_t stride = 0, vertexCount = 0;
			std::shared_ptr<const DX12::IlluminationSource> illumination;
			std::weak_ptr<const DX12::Shape> covering;
			bool recheck = false, batchPublication = false;
			DX12::ReferencePlacement source;
		};
		struct CaptureResult
		{
			bool keep = false;
			uint64_t preparedRevision = 0;
			std::weak_ptr<const DX12::Shape> covering{};
		};
		CaptureResult Process(const Packet& packet, DX12::RuntimeUpdate* update = nullptr);
		void PublishBatch(std::span<Packet> batch) noexcept;
		std::mutex publicationMutex;
		void Complete(uint64_t epoch, uint64_t objectKey, uint64_t identity, CaptureResult result, Packet* recycle = nullptr) noexcept;
		void Invalidate() noexcept;
		void ResetCaptureLocked(bool preserveObservations = false);

		std::mutex mutex;
		std::condition_variable finished;
		static constexpr size_t kPacketsPerBatch = 8;
		std::array<CopyStreams, kPacketsPerBatch> recycled;
		std::vector<Packet> staged;
		size_t outstanding = 0;
		bool closing = false;
		struct CaptureRecord
		{
			uint64_t identity = 0, preparedRevision = 0;
			std::weak_ptr<const DX12::Shape> covering{};
		};
		std::unordered_map<uint64_t, CaptureRecord> captured;
		std::unordered_set<uint64_t> pending, canceled;
		struct TrackedObject
		{
			uint64_t key;
			uint8_t participation;
			DX12::ReferencePlacement source;
		};
		std::unordered_map<uintptr_t, TrackedObject> trackedObjects;
		std::array<std::atomic<uint64_t>, 1024> trackedFilter{};
		void MarkTracked(uintptr_t object) noexcept;
		bool MayTrack(uintptr_t object) const noexcept;
		bool RejectLocked(uintptr_t object) noexcept;
		std::atomic<uint64_t> holdEpoch{ 0 };
		struct Observation
		{
			uint64_t identity = 0;
			uint32_t frame = 0, count = 0;
		};
		std::unordered_map<uint64_t, Observation> stableObservations;
		uint32_t lastObservationPrune = 0;
		uint32_t copyFrame = UINT32_MAX;
		uint64_t copyBytes = 0;
		double copyUs = 0;
		DX12::SubcellKey activeCenter{};
		uint32_t activeSize = 0;
		bool activeWholeCell = false;
		uint64_t generation = 0;
	};
}
