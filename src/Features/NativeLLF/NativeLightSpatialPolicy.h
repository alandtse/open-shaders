#pragma once

#include "Features/DX12/NativeLightPublication.h"
#include <memory>

namespace NativeLLF::SpatialPolicy
{
	/** @brief World-space emitter position. */
	struct Position
	{
		float x = 0, y = 0, z = 0;
		/** @brief Compares two positions. */
		bool operator==(const Position&) const = default;
	};

	/** @brief Spatial grouping source with position, identity and emitter flags. */
	struct Source
	{
		Position position;
		uint32_t referenceID = 0;
		uint64_t runtimeIdentity = 0;
		bool spot = false, carried = false;
		/** @brief Compares two spatial sources. */
		bool operator==(const Source&) const = default;
	};

	/** @brief Inputs that identify one grouping publication. */
	struct Signature
	{
		uint32_t scope = 0, frame = 0;
		uint64_t revision = 0;
		DX12Native::NativeLightSettings settings;
		std::vector<Source> prepared, runtime;
	};

	/** @brief Reports whether two grouping signatures are identical. */
	inline bool SameSignature(const Signature& a, const Signature& b)
	{
		return a.scope == b.scope && a.revision == b.revision && a.settings == b.settings &&
		       a.prepared == b.prepared && a.runtime == b.runtime;
	}

	/** @brief Reports whether two signatures share the same logical emitter membership. */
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

	/** @brief Reports whether a ready grouping can serve the current signature. */
	inline bool CanReuseGrouping(const Signature& ready, const Signature& current, uint32_t interval)
	{
		return SameSignature(ready, current) ||
		       (SameMembership(ready, current) && !DX12Native::NativeLightObservationDue(current.frame, ready.frame, interval));
	}

	/** @brief Immutable grouping publication produced from one signature. */
	struct Publication
	{
		Signature signature;
		DX12Native::FullShadowGrouping grouping;
	};

	/** @brief Reports whether two point emitters may be grouped together. */
	inline bool Compatible(const Source& a, const Source& b)
	{
		return !a.spot && !b.spot && !a.carried && !b.carried;
	}

	/** @brief Builds full-shadow light grouping in parallel shards. */
	struct ParallelGrouping
	{
		/** @brief Spatial index type used for grouping. */
		using Index = DX12Native::FullShadowDetail::SpatialIndex<Source>;
		std::shared_ptr<Publication> publication;
		Index preparedIndex, runtimeIndex;
		std::vector<size_t> nearest;
		std::vector<std::vector<size_t>> forests;

		/** @brief Creates a grouping job for a signature with the requested shard count. */
		ParallelGrouping(Signature signature, size_t shards) :
			publication(std::make_shared<Publication>()),
			preparedIndex(signature.settings.exclude), runtimeIndex(signature.settings.unify),
			nearest(signature.runtime.size(), SIZE_MAX),
			forests(std::max<size_t>(1, shards))
		{
			publication->signature = std::move(signature);
		}

		/** @brief Builds the spatial index for prepared or runtime sources. */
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

		/** @brief Finds the nearest prepared anchor for runtime sources in a range. */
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

		/** @brief Returns the representative of a union-find set with path compression. */
		static size_t Root(std::vector<size_t>& parent, size_t i)
		{
			while (parent[i] != i) {
				parent[i] = parent[parent[i]];
				i = parent[i];
			}
			return i;
		}

		/** @brief Unions two union-find sets. */
		static void Join(std::vector<size_t>& parent, size_t a, size_t b)
		{
			a = Root(parent, a);
			b = Root(parent, b);
			if (a != b)
				parent[std::max(a, b)] = std::min(a, b);
		}

		/** @brief Discovers runtime groups within one shard. */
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

		/** @brief Merges shard forests and writes the final grouping. */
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
			// Lowest original ordinal is the anchor; both group and member ordering match the previous serial breadth-first construction.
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

}
