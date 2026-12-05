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
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace DX12Native
{
	/** @brief Borrowed rigid CPU arrays, valid only inside the SCM cull callback. */
	struct RuntimeGeometryCandidate
	{
		std::string referenceKey, shapeName;
		std::array<float, 12> transform{};
		const uint8_t* vertices = nullptr;
		const uint16_t* indices = nullptr;
		uint32_t stride = 0, vertexCount = 0, triangleCount = 0;
		float centerX = 0, centerY = 0;
		uint64_t objectIdentity = 0;     // Per-session BSGeometry identity independent of NIF shape names.
		// Key of the drawn shape, unset when not computed.
		std::optional<HeldGeometryKey> heldKey;
		std::optional<AlphaMaterial> alpha;
		AlphaVertexLayout alphaLayout;
		std::shared_ptr<const AlphaImage> alphaImage;
	};

	/** @brief Bounded CPU-only SCM capture, with ordered native-pool conversion/publication. */
	class RuntimeGeometryCapture
	{
	public:
		RuntimeGeometryCapture();
		~RuntimeGeometryCapture();
		RuntimeGeometryCapture(const RuntimeGeometryCapture&) = delete;
		RuntimeGeometryCapture& operator=(const RuntimeGeometryCapture&) = delete;

		/** @brief No D3D calls, GPU readbacks or waits. */
		void Observe(const RuntimeGeometryCandidate& candidate, uint32_t frame,
			const std::shared_ptr<const DX12::Grid>& grid);
		/** @brief True when the shape with this HeldGeometryKey is already held under this grid, so the caller can skip building its candidate. Takes no lock. */
		[[nodiscard]] bool Holds(const HeldGeometryKey& heldKey, const DX12::Grid& grid) const;
		void Reset();

	private:
		struct Packet
		{
			uint64_t identity = 0, runtimeObjectKey = 0, generation = 0;
			DX12::CasterSource casterSource;
			DX12::SubcellKey sourceCenter{};
			std::array<float, 12> transform{};
			uint32_t stride = 0, vertexCount = 0;
			float centerX = 0, centerY = 0;
			std::optional<AlphaMaterial> alpha;
			AlphaVertexLayout alphaLayout;
			std::shared_ptr<const AlphaImage> alphaImage;
			std::vector<uint8_t> vertices;
			std::vector<uint16_t> indices;
		};
		bool Process(const Packet& packet);
		void Complete(uint64_t epoch, uint64_t identity, bool keep) noexcept;
		void Invalidate() noexcept;

		std::mutex mutex;
		std::condition_variable finished;
		size_t outstanding = 0;
		bool closing = false;
		std::unordered_set<uint64_t> captured;
		std::unordered_set<uint64_t> pending;
		std::atomic<uint64_t> holdEpoch{ 0 };
		std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> stableObservations;
		DX12::SubcellKey activeCenter{};
		uint32_t activeSize = 0;
		uint64_t generation = 0;
	};
}
