#pragma once

#include "Features/GPUParticles/EmissionMath.h"
#include "Features/GPUParticles/RuntimeKernel.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace GPUParticlesRuntime
{
	/** @brief One pool slot; mirrors ParticleData in Shaders/GPUParticles/Common.hlsli. */
	struct ParticleData
	{
		float position[3];
		float life;
		float velocity[3];
		float maxLife;
		float size;
		float color[3];
		uint32_t instanceSlot;
		float padding[3];
	};
	static_assert(sizeof(ParticleData) == 64);

	/** @brief One live instance's emit and simulate inputs; mirrors InstanceSimData in Common.hlsli. */
	struct InstanceSimData
	{
		float positionAndRadius[4];
		float prevPositionAndSpread[4];
		float directionAndSpeedMin[4];
		float gravityAndSpeedMax[4];
		float lifeAndSurfaceBias[4];
		float halfExtentsAndHeight[4];
		uint32_t slotParams[4];
		uint32_t shapeParams[4];
	};
	static_assert(sizeof(InstanceSimData) == 128);

	/** @brief Spawn lanes [prefixStart, prefixEnd) of one emit dispatch belong to one row; mirrors EmitPrefixEntry. */
	struct EmitPrefixEntry
	{
		uint32_t prefixEnd;
		uint32_t prefixStart;
		uint32_t instanceRow;
		uint32_t spawnCount;
	};
	static_assert(sizeof(EmitPrefixEntry) == 16);

	/** @brief One 64-slot chunk of a live instance's pool range; mirrors ActiveSlabChunk. */
	struct ActiveSlabChunk
	{
		uint32_t chunkBase;
		uint32_t instanceRow;
	};
	static_assert(sizeof(ActiveSlabChunk) == 8);

	inline constexpr uint32_t kChunkSlots = 64;

	/** @brief What one preset feeds the emit and simulate passes, indexed like its ArchetypeSummary. */
	struct EmitterParams
	{
		float rate = 0.0f;
		uint32_t maxPerFrame = 0;
		float direction[3] = { 0.0f, 0.0f, 1.0f };
		float spread = 0.0f;
		float speedMin = 0.0f;
		float speedMax = 0.0f;
		float gravity[3] = { 0.0f, 0.0f, 0.0f };
		float lifeMin = 1.0f;
		float lifeMax = 1.0f;
		uint32_t shapeType = 0;
		uint32_t shapeMode = 1;
		float radius = 0.0f;
		float height = 0.0f;
		float halfExtents[3] = { 0.0f, 0.0f, 0.0f };
		float surfaceBias = 0.0f;
	};

	/** @brief One frame's uploads for the emit and simulate dispatches; the vectors are reused between frames. */
	struct FramePlan
	{
		std::vector<InstanceSimData> instances;
		std::vector<EmitPrefixEntry> prefix;
		std::vector<ActiveSlabChunk> chunks;
		uint32_t totalSpawns = 0;
	};

	/**
	 * @brief Fills @p a_out from every active or draining instance and advances each one's spawn carry, burst and last position.
	 * @param a_hostPosition Called as (const InstanceRecord&, float[3]) for an instance that follows a host; false means the host is gone.
	 * @param a_spawnBudget The most particles the whole frame may spawn; what a burst loses to it stays queued.
	 */
	template <class HostPosition>
	void BuildFramePlan(RuntimeKernel& a_kernel, std::span<const EmitterParams> a_params, uint32_t a_deadCountBase, float a_simDt, bool a_paused,
		uint32_t a_spawnBudget, HostPosition&& a_hostPosition, std::vector<PendingSlabClear>& a_outClears, FramePlan& a_out)
	{
		a_out.instances.clear();
		a_out.prefix.clear();
		a_out.chunks.clear();
		a_out.totalSpawns = 0;
		const bool advance = !a_paused && a_simDt > 0.0f;

		for (size_t index = 0; index < a_kernel.Live().size();) {
			const uint32_t slot = a_kernel.Live()[index];
			auto& record = a_kernel.Record(slot);
			const bool emits = record.state == InstanceState::Active;
			if ((!emits && record.state != InstanceState::Draining) || !record.slab.valid || record.archetypeIndex >= a_params.size()) {
				++index;
				continue;
			}

			float position[3] = { record.worldPos[0], record.worldPos[1], record.worldPos[2] };
			if (emits && !record.UsesOwnPosition() && !a_hostPosition(record, position)) {
				a_kernel.MarkHostLost(record.token, a_outClears);
				if (index < a_kernel.Live().size() && a_kernel.Live()[index] != slot)
					continue;
			}
			const bool spawning = advance && record.state == InstanceState::Active && record.active;
			const float* previous = record.hasLastWorldPos ? record.lastWorldPos : position;
			const auto& params = a_params[record.archetypeIndex];
			const uint32_t row = static_cast<uint32_t>(a_out.instances.size());

			a_out.instances.push_back({
				.positionAndRadius = { position[0], position[1], position[2], params.radius },
				.prevPositionAndSpread = { previous[0], previous[1], previous[2], params.spread },
				.directionAndSpeedMin = { params.direction[0], params.direction[1], params.direction[2], params.speedMin },
				.gravityAndSpeedMax = { params.gravity[0], params.gravity[1], params.gravity[2], params.speedMax },
				.lifeAndSurfaceBias = { params.lifeMin, params.lifeMax, params.surfaceBias, 0.0f },
				.halfExtentsAndHeight = { params.halfExtents[0], params.halfExtents[1], params.halfExtents[2], params.height },
				.slotParams = { record.slab.slotBase, record.slab.quota, slot, a_deadCountBase + slot },
				.shapeParams = { params.shapeType, params.shapeMode, 0u, spawning ? 1u : 0u },
			});
			for (uint32_t base = 0; base < record.slab.quota; base += kChunkSlots)
				a_out.chunks.push_back({ record.slab.slotBase + base, row });

			if (spawning) {
				const auto step = NextSpawn(params.rate, record.rateScale, a_simDt, record.spawnCarry, params.maxPerFrame, record.pendingBurstCount,
					record.slab.quota);
				const uint32_t granted = std::min(step.count, a_spawnBudget - a_out.totalSpawns);
				record.pendingBurstCount = std::min(record.pendingBurstCount, step.count - granted);
				record.spawnCarry = step.carry;
				if (granted != 0) {
					a_out.prefix.push_back({ a_out.totalSpawns + granted, a_out.totalSpawns, row, granted });
					a_out.totalSpawns += granted;
				}
			}
			if (advance) {
				std::ranges::copy(position, record.lastWorldPos);
				record.hasLastWorldPos = true;
			}
			++index;
		}
	}
}
