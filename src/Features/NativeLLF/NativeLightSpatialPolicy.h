#pragma once

#include "Features/DX12/NativeLightPublication.h"

namespace NativeLLF::SpatialPolicy
{
	struct Position { float x = 0, y = 0, z = 0; bool operator==(const Position&) const = default; };

	// Only effective lighting semantics participate in grouping. Neither SCM
	// ownership nor a placed reference ID is a spatial compatibility condition.
	struct Compatibility
	{
		std::array<uint32_t, 4> rooms{};
		uint32_t flags = 0;
		float pointType = 0, inverseRadius = 0, fadeZone = 0, sizeBias = 0;
		bool eligible = false, mergeable = true;
		bool operator==(const Compatibility&) const = default;
	};

	struct Source
	{
		Position position;
		uint32_t referenceID = 0;
		uint64_t runtimeIdentity = 0;
		Compatibility compatibility;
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
				x.compatibility == y.compatibility &&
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
		return a.compatibility.mergeable && b.compatibility.mergeable &&
			a.compatibility == b.compatibility;
	}

	// Prepared anchors always win over compatible nearby runtime emitters.
	// Keep all excluded ordinals even when additive emission is disabled.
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
				if (s.prepared[i].compatibility.mergeable && FinitePosition(s.prepared[i]))
					preparedIndex.Add(s.prepared[i], i);

		std::vector<bool> consumed(s.runtime.size(), false);
		for (size_t i = 0; i < s.runtime.size(); ++i) {
			const auto& light = s.runtime[i];
			if (!light.compatibility.mergeable || !FinitePosition(light))
				continue;
			size_t nearest = s.prepared.size();
			double nearestDistance = double(s.settings.exclude) * s.settings.exclude;
			if (s.settings.exclude)
				preparedIndex.Visit(light, [&](size_t j) {
					if (!Compatible(light, s.prepared[j])) return false;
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
			if (consumed[i]) continue;
			consumed[i] = true;
			auto& group = result.runtimeGroups.emplace_back();
			group.push_back(i);
			const auto& anchor = s.runtime[i];
			if (s.settings.unify && anchor.compatibility.mergeable && FinitePosition(anchor))
				runtimeIndex.Visit(anchor, [&](size_t j) {
					if (!consumed[j] && Compatible(anchor, s.runtime[j]) &&
						Within(anchor.position, s.runtime[j].position, s.settings.unify)) {
						consumed[j] = true;
						group.push_back(j);
					}
					return false;
				});
			std::ranges::sort(group);
		}
	}
}
