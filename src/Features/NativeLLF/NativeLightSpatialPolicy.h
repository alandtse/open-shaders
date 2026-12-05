#pragma once

#include "Features/DX12/NativeLightPublication.h"
#include <memory>

namespace NativeLLF::SpatialPolicy
{
	struct Position
	{
		float x = 0, y = 0, z = 0;
		bool operator==(const Position&) const = default;
	};

	// Spatial grouping knows only position, identity and whether an emitter
	// is directional or carried. No LLF/SCM metadata can veto point-light grouping.
	struct Source
	{
		Position position;
		uint32_t referenceID = 0;
		uint64_t runtimeIdentity = 0;
		bool spot = false, carried = false;
		bool operator==(const Source&) const = default;
	};

	struct Signature
	{
		uint32_t scope = 0, frame = 0;
		uint64_t revision = 0;
		DX12Native::NativeLightSettings settings;
		std::vector<Source> prepared, runtime;
	};

	inline bool SameSignature(const Signature& a, const Signature& b)
	{
		return a.scope == b.scope && a.revision == b.revision && a.settings == b.settings &&
		       a.prepared == b.prepared && a.runtime == b.runtime;
	}

	inline bool SameMembership(const Signature& a, const Signature& b)
	{
		const auto sameSource = [](const Source& x, const Source& y) {
			return x.referenceID == y.referenceID && x.runtimeIdentity == y.runtimeIdentity &&
			       x.spot == y.spot && x.carried == y.carried &&
			       // Anonymous particle records have no persistent emitter identity.
			       (x.runtimeIdentity || x.position == y.position);
		};
		return a.scope == b.scope && a.revision == b.revision && a.settings == b.settings &&
		       a.prepared == b.prepared && std::ranges::equal(a.runtime, b.runtime, sameSource);
	}

	inline bool CanReuseGrouping(const Signature& ready, const Signature& current, uint32_t interval)
	{
		return SameSignature(ready, current) ||
		       (SameMembership(ready, current) && !DX12Native::NativeLightObservationDue(current.frame, ready.frame, interval));
	}

	struct Publication
	{
		Signature signature;
		DX12Native::FullShadowGrouping grouping;
	};

	inline bool Compatible(const Source& a, const Source& b)
	{
		return !a.spot && !b.spot && !a.carried && !b.carried;
	}

	// Staged parallel discovery, followed by deterministic union. Each shard
	// owns its forest; memory is O(shards * emitters), not O(neighbor pairs).
	struct ParallelGrouping
	{
		using Index = DX12Native::FullShadowDetail::SpatialIndex<Source>;
		std::shared_ptr<Publication> publication;
		Index preparedIndex, runtimeIndex;
		std::vector<size_t> nearest;
		std::vector<std::vector<size_t>> forests;

		ParallelGrouping(Signature signature, size_t shards) :
			publication(std::make_shared<Publication>()),
			preparedIndex(signature.settings.exclude), runtimeIndex(signature.settings.unify),
			nearest(signature.runtime.size(), SIZE_MAX),
			forests(std::max<size_t>(1, shards))
		{
			publication->signature = std::move(signature);
		}

		void BuildIndex(size_t which)
		{
			using namespace DX12Native::FullShadowDetail;
			const auto& s = publication->signature;
			const auto& sources = which == 0 ? s.prepared : s.runtime;
			auto& index = which == 0 ? preparedIndex : runtimeIndex;
			if (!(which == 0 ? s.settings.exclude : s.settings.unify))
				return;
			for (size_t i = 0; i < sources.size(); ++i)
				if (!sources[i].spot && FinitePosition(sources[i]))
					index.Add(sources[i], i);
		}

		void FindAnchors(size_t first, size_t end)
		{
			using namespace DX12Native::FullShadowDetail;
			const auto& s = publication->signature;
			if (!s.settings.exclude)
				return;
			for (size_t i = first; i < end; ++i) {
				const auto& light = s.runtime[i];
				if (light.spot || !FinitePosition(light))
					continue;
				double distance = double(s.settings.exclude) * s.settings.exclude;
				size_t best = s.prepared.size();
				preparedIndex.Visit(light, [&](size_t j) {
					if (Compatible(light, s.prepared[j])) {
						const double d = DistanceSquared(light.position, s.prepared[j].position);
						if (d < distance || (d == distance && j < best)) {
							distance = d;
							best = j;
						}
					}
					return false;
				});
				if (best != s.prepared.size())
					nearest[i] = best;
			}
		}

		static size_t Root(std::vector<size_t>& parent, size_t i)
		{
			while (parent[i] != i) {
				parent[i] = parent[parent[i]];
				i = parent[i];
			}
			return i;
		}

		static void Join(std::vector<size_t>& parent, size_t a, size_t b)
		{
			a = Root(parent, a);
			b = Root(parent, b);
			if (a != b)
				parent[std::max(a, b)] = std::min(a, b);
		}

		void Discover(size_t shard)
		{
			using namespace DX12Native::FullShadowDetail;
			const auto& s = publication->signature;
			if (!s.settings.unify)
				return;
			auto& parent = forests[shard];
			const size_t count = s.runtime.size();
			parent.resize(count);
			for (size_t i = 0; i < count; ++i)
				parent[i] = i;
			const size_t first = count * shard / forests.size();
			const size_t end = count * (shard + 1) / forests.size();
			for (size_t i = first; i < end; ++i) {
				const auto& light = s.runtime[i];
				if (nearest[i] != SIZE_MAX || light.spot || light.carried || !FinitePosition(light))
					continue;
				runtimeIndex.Visit(light, [&](size_t j) {
					if (j > i && nearest[j] == SIZE_MAX && Compatible(light, s.runtime[j]) &&
						Within(light.position, s.runtime[j].position, s.settings.unify))
						Join(parent, i, j);
					return false;
				});
			}
		}

		void Finish()
		{
			const auto& s = publication->signature;
			auto& result = publication->grouping;
			result.preparedRuntime.assign(s.prepared.size(), {});
			result.runtimeGroups.clear();
			std::vector<size_t> parent(s.runtime.size()), group(s.runtime.size(), SIZE_MAX);
			for (size_t i = 0; i < parent.size(); ++i)
				parent[i] = i;
			for (const auto& forest : forests)
				for (size_t i = 0; i < forest.size(); ++i)
					if (forest[i] != i)
						Join(parent, i, forest[i]);
			// Lowest original ordinal is the anchor; both group and member
			// ordering match the previous serial breadth-first construction.
			for (size_t i = 0; i < parent.size(); ++i) {
				if (nearest[i] != SIZE_MAX) {
					result.preparedRuntime[nearest[i]].push_back(i);
					continue;
				}
				const auto root = Root(parent, i);
				if (group[root] == SIZE_MAX) {
					group[root] = result.runtimeGroups.size();
					result.runtimeGroups.emplace_back();
				}
				result.runtimeGroups[group[root]].push_back(i);
			}
		}
	};

	// Prepared anchors always win over compatible nearby runtime emitters.
	// Keep all excluded ordinals for the peak-emission reduction.
	// Runtime groups are spatially anchored, not tied to an engine owner.
	inline void BuildGrouping(Publication& publication)
	{
		using namespace DX12Native::FullShadowDetail;
		const auto& s = publication.signature;
		auto& result = publication.grouping;
		result.preparedRuntime.assign(s.prepared.size(), {});
		result.runtimeGroups.clear();
		SpatialIndex<Source> preparedIndex(s.settings.exclude);
		SpatialIndex<Source> runtimeIndex(s.settings.unify);
		if (s.settings.exclude)
			for (size_t i = 0; i < s.prepared.size(); ++i)
				if (!s.prepared[i].spot && FinitePosition(s.prepared[i]))
					preparedIndex.Add(s.prepared[i], i);

		std::vector<bool> consumed(s.runtime.size(), false);
		for (size_t i = 0; i < s.runtime.size(); ++i) {
			const auto& light = s.runtime[i];
			if (light.spot || !FinitePosition(light))
				continue;
			size_t nearest = s.prepared.size();
			double nearestDistance = double(s.settings.exclude) * s.settings.exclude;
			if (s.settings.exclude)
				preparedIndex.Visit(light, [&](size_t j) {
					if (!Compatible(light, s.prepared[j]))
						return false;
					const double distance = DistanceSquared(light.position, s.prepared[j].position);
					if (distance < nearestDistance || (distance == nearestDistance && j < nearest)) {
						nearest = j;
						nearestDistance = distance;
					}
					return false;
				});
			if (nearest != s.prepared.size()) {
				result.preparedRuntime[nearest].push_back(i);
				consumed[i] = true;
			} else if (s.settings.unify) {
				runtimeIndex.Add(light, i);
			}
		}

		for (size_t i = 0; i < s.runtime.size(); ++i) {
			if (consumed[i])
				continue;
			consumed[i] = true;
			auto& group = result.runtimeGroups.emplace_back();
			group.push_back(i);
			const auto& anchor = s.runtime[i];
			if (s.settings.unify && !anchor.spot && FinitePosition(anchor))
				for (size_t member = 0; member < group.size(); ++member) {
					const auto& neighbor = s.runtime[group[member]];
					runtimeIndex.Visit(neighbor, [&](size_t j) {
						if (!consumed[j] && Compatible(neighbor, s.runtime[j]) &&
							Within(neighbor.position, s.runtime[j].position, s.settings.unify)) {
							consumed[j] = true;
							group.push_back(j);
						}
						return false;
					});
				}
			std::ranges::sort(group);
		}
	}
}
