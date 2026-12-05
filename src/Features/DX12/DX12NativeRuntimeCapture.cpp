#include "DX12NativeRuntimeCapture.h"
#include "DX12TaskScheduler.h"
#include "DX12ShapeEquivalence.h"
#include "NativeAlphaCoverage.h"
#include "SystemMemoryBudget.h"

#include "Globals.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <ranges>

namespace DX12Native
{
	namespace
	{
		constexpr size_t kPacketLimit = 128;
		constexpr uint64_t kFnvPrime = 1099511628211ull;
		constexpr uint64_t kFnvOffset = 14695981039346656037ull;

		uint64_t ObjectHash(const RuntimeGeometryCandidate& source)
		{
			uint64_t hash = kFnvOffset;
			const auto add = [&](unsigned char value) { hash = (hash ^ value) * kFnvPrime; };
			for (unsigned char c : source.referenceKey) add(c);
			add(0);
			for (unsigned char c : source.shapeName) add(c);
			add(0);
			for (unsigned n = 0; n < 8; ++n)
				add(static_cast<unsigned char>(source.objectIdentity >> (n * 8)));
			return hash;
		}

		uint64_t StableObjectKey(const RuntimeGeometryCandidate& source)
		{
			if (!source.objectIdentity)
				return 0;
			const auto hash = ObjectHash(source);
			return hash ? hash : 1;
		}

		uint64_t Identity(const RuntimeGeometryCandidate& source)
		{
			uint64_t hash = ObjectHash(source);
			const auto add = [&](unsigned char value) { hash = (hash ^ value) * kFnvPrime; };
			for (float value : source.transform) {
				const uint32_t bits = std::bit_cast<uint32_t>(value);
				for (unsigned n = 0; n < 4; ++n)
					add(static_cast<unsigned char>(bits >> (n * 8)));
			}
			for (uint32_t value : { source.vertexCount, source.triangleCount })
				for (unsigned n = 0; n < 4; ++n)
					add(static_cast<unsigned char>(value >> (n * 8)));
			if (source.alpha && source.alphaImage) {
				const auto key = Util::ContentHash::CombineHashes(AlphaMaterialKey(*source.alpha), source.alphaImage->fingerprint);
				for (auto byte : std::as_bytes(std::span(&key, 1)))
					add(std::to_integer<unsigned char>(byte));
			}
			return hash ? hash : 1;
		}

		uint64_t NextHoldEpoch() noexcept
		{
			static std::atomic<uint64_t> counter{ 0 };
			return ++counter;
		}

		HeldGeometryCache& ThreadHeldCache()
		{
			thread_local HeldGeometryCache cache;
			return cache;
		}

		HeldGeometryScope HoldScope(uint64_t epoch, const DX12::Grid& grid) noexcept
		{
			const auto& center = grid.requested.front();
			return { epoch, center.scope, center.x, center.y, grid.size };
		}

	}

	RuntimeGeometryCapture::RuntimeGeometryCapture()
	{
		holdEpoch.store(NextHoldEpoch(), std::memory_order_release);
	}

	RuntimeGeometryCapture::~RuntimeGeometryCapture()
	{
		std::unique_lock lock(mutex);
		closing = true;
		++generation;
		Invalidate();
		finished.wait(lock, [&] { return outstanding == 0; });
	}

	void RuntimeGeometryCapture::Reset()
	{
		std::scoped_lock lock(mutex);
		++generation;
		Invalidate();
		captured.clear();
		pending.clear();
		stableObservations.clear();
		activeCenter = {};
		activeSize = 0;
	}

	void RuntimeGeometryCapture::Invalidate() noexcept
	{
		holdEpoch.store(NextHoldEpoch(), std::memory_order_release);
	}

	bool RuntimeGeometryCapture::Holds(const HeldGeometryKey& heldKey, const DX12::Grid& grid) const
	{
		return ThreadHeldCache().Holds(heldKey, HoldScope(holdEpoch.load(std::memory_order_acquire), grid));
	}

	void RuntimeGeometryCapture::Observe(const RuntimeGeometryCandidate& candidate, uint32_t frame,
		const std::shared_ptr<const DX12::Grid>& grid)
	{
		if (!grid || !grid->requested.front().scope || !candidate.vertices || !candidate.indices ||
			candidate.referenceKey.empty() || candidate.shapeName.empty() ||
			candidate.stride < 16 || candidate.stride > 256 ||
			!candidate.vertexCount || !candidate.triangleCount)
			return;
		const uint64_t vertexBytes = uint64_t(candidate.stride) * candidate.vertexCount;
		const uint64_t indexCount = uint64_t(candidate.triangleCount) * 3;
		const uint64_t bytes = vertexBytes + indexCount * sizeof(uint16_t);
		if (!bytes || indexCount > UINT32_MAX)
			return;
		const auto center = grid->requested.front();
		const uint64_t id = Identity(candidate);
		const uint64_t stableKey = StableObjectKey(candidate);
		uint64_t admittedGeneration = 0;
		{
			std::scoped_lock lock(mutex);
			if (closing)
				return;
			if (activeCenter != center || activeSize != grid->size) {
				++generation;
				Invalidate();
				activeCenter = center;
				activeSize = grid->size;
				captured.clear();
				pending.clear();
				stableObservations.clear();
			}
			if (!captured.contains(id)) {
				// Avoid freezing moving clutter and actor attachments into TLAS. One observation per engine frame, irrespective of pass multiplicity.
				if (stableObservations.size() >= 8192 && !stableObservations.contains(id)) {
					// Drop observations that have not been visible recently instead of permanently locking out later furniture in a large cell.
					std::erase_if(stableObservations, [frame](const auto& entry) {
						return frame - entry.second.first > 120u;
					});
					if (stableObservations.size() >= 8192)
						return;
				}
				auto& seen = stableObservations[id];
				if (seen.first != frame) {
					// Require consecutive visible frames, not three observations scattered across unrelated camera positions.
					if (frame - seen.first > 4u)
						seen.second = 0;
					seen.first = frame;
					seen.second = std::min(seen.second + 1u, 3u);
				}
				if (seen.second < 3)
					return;
			}
			if (captured.contains(id)) {
				if (candidate.heldKey && !pending.contains(id))
					ThreadHeldCache().Remember(*candidate.heldKey, HoldScope(holdEpoch.load(std::memory_order_relaxed), *grid));
				return;
			}
			if (outstanding >= kPacketLimit || !DX12::HasAvailableSystemMemory(bytes))
				return;
			captured.insert(id);
			pending.insert(id);
			++outstanding;
			admittedGeneration = generation;
		}

		bool transferred = false;
		const SKSE::stl::scope_exit reservation([&]() noexcept {
			if (!transferred)
				Complete(admittedGeneration, id, false);
		});
		try {
			const auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return;
			Packet packet;
			packet.identity = id;
			packet.runtimeObjectKey = stableKey;
			packet.casterSource = { uintptr_t(candidate.objectIdentity), reinterpret_cast<uintptr_t>(candidate.vertices),
				reinterpret_cast<uintptr_t>(candidate.indices), candidate.vertexCount, uint32_t(indexCount), candidate.stride, 0 };
			packet.sourceCenter = center;
			packet.transform = candidate.transform;
			packet.stride = candidate.stride;
			packet.vertexCount = candidate.vertexCount;
			packet.centerX = candidate.centerX;
			packet.centerY = candidate.centerY;
			packet.vertices.resize(static_cast<size_t>(vertexBytes));
			std::memcpy(packet.vertices.data(), candidate.vertices, packet.vertices.size());
			packet.indices.assign(candidate.indices, candidate.indices + indexCount);
			packet.alpha = candidate.alpha;
			packet.alphaLayout = candidate.alphaLayout;
			packet.alphaImage = candidate.alphaImage;
			packet.generation = admittedGeneration;
			{
				std::scoped_lock lock(mutex);
				if (closing || generation != admittedGeneration || activeCenter != center || activeSize != grid->size)
					return;
				// The serial native lane preserves observation order for the same physical object. Other native producers run independently.
				transferred = scheduler->TrySubmit(DX12::TaskLane::RuntimeGeometry, [this, scheduler, packet = std::move(packet)] {
					bool keep = false;
					const SKSE::stl::scope_exit completion([&]() noexcept {
						Complete(packet.generation, packet.identity, keep);
					});
					try {
						if (globals::game::quitGame) {
							scheduler->RecordCancellation(DX12::TaskLane::RuntimeGeometry);
							return;
						}
						keep = Process(packet);
					} catch (...) {
						logger::warn("[DX12] Runtime geometry conversion failed");
					}
				});
			}
		} catch (...) {
			// The reservation guard releases failed/canceled observations.
		}
	}

	void RuntimeGeometryCapture::Complete(uint64_t epoch, uint64_t identity, bool keep) noexcept
	{
		std::scoped_lock lock(mutex);
		if (generation == epoch) {
			pending.erase(identity);
			if (!keep)
				captured.erase(identity);
		}
		--outstanding;
		finished.notify_all();
	}

	bool RuntimeGeometryCapture::Process(const Packet& packet)
	{
		{
			std::scoped_lock lock(mutex);
			if (closing || packet.generation != generation)
				return false;
		}
		auto shape = std::make_shared<DX12::Shape>();
		shape->identity = packet.identity;
		shape->runtimeObjectKey = packet.runtimeObjectKey;
		shape->casterSource = packet.casterSource;
		shape->transform = packet.transform;
		shape->positions.reserve(packet.vertexCount);
		bool usable = true;
		for (uint32_t i = 0; i < packet.vertexCount; ++i) {
			float xyz[3];
			std::memcpy(xyz, packet.vertices.data() + size_t(i) * packet.stride, sizeof(xyz));
			if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || !std::isfinite(xyz[2])) {
				usable = false;
				break;
			}
			shape->positions.push_back({ xyz[0], xyz[1], xyz[2] });
		}
		if (!usable || !std::ranges::all_of(packet.indices,
						   [&](uint16_t index) { return index < packet.vertexCount; })) {
			return false;
		}
		shape->indices.assign(packet.indices.begin(), packet.indices.end());
		if (packet.alpha) {
			shape->alpha = BuildAlphaGeometry(packet.vertices.data(), packet.vertexCount, packet.alphaLayout, *packet.alpha, packet.alphaImage);
			if (!shape->alpha)
				return false;
		}
		shape->mesh = DX12::MeshKey(std::as_bytes(std::span(shape->positions)), std::as_bytes(std::span(shape->indices)), bool(shape->alpha));

		const auto grid = globals::features::dx12Resources.GetGrid();
		if (!grid || !grid->requested.front().scope ||
			grid->requested.front().scope != packet.sourceCenter.scope) {
			return false;
		}
		const auto x = DX12::Coordinate(packet.centerX, grid->size);
		const auto y = DX12::Coordinate(packet.centerY, grid->size);
		if (!x || !y || (!grid->wholeCell && !std::ranges::contains(grid->requested, DX12::SubcellKey{ grid->requested.front().scope, *x, *y }))) {
			return false;
		}
		bool preparedOwns = false;
		for (const auto& tile : grid->resident) {
			if (!tile)
				continue;
			for (const auto& prepared : tile->shapes)
				if (prepared && DX12::EquivalentGeometry(*prepared, *shape)) {
					preparedOwns = true;
					break;
				}
			if (preparedOwns)
				break;
		}
		if (preparedOwns)
			return true;
		// Serialize the final revision check with reset. The resource grid owns the immutable residency/geometry revision and its own publication lock.
		std::scoped_lock lock(mutex);
		if (closing || packet.generation != generation)
			return false;
		const bool published = globals::features::dx12Resources.PublishRuntimeShape(
			std::move(shape), packet.centerX, packet.centerY, packet.sourceCenter.scope);
		if (published) {
			if (const auto scheduler = DX12::PeekTaskScheduler())
				scheduler->RecordPublication(DX12::TaskLane::RuntimeGeometry);
		}
		return published;
	}
}
