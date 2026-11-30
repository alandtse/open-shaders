#pragma once

#include "Features/DX12/NativeLightPublication.h"

namespace NativeLLF::SpatialPolicy
{
	struct Position { float x = 0, y = 0, z = 0; bool operator==(const Position&) const = default; };
	struct Source
	{
		Position position;
		uint32_t referenceID = 0;
		uint64_t runtimeIdentity = 0;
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
			return x.referenceID == y.referenceID && x.runtimeIdentity == y.runtimeIdentity;
		};
		return a.scope == b.scope && a.revision == b.revision && a.settings == b.settings &&
			a.prepared == b.prepared && std::ranges::equal(a.runtime, b.runtime, sameSource);
	}

	// Match the RT Shadows observation cadence, while keeping source membership
	// exact and always applying fresh lighting values. A changing geometry or
	// settings generation may never consume an older spatial grouping.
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
	inline void BuildGrouping(Publication& publication)
	{
		// The shared baseline algorithm needs an emission record; only its
		// membership result is retained. Radiance is evaluated on the render frame.
		struct Record : Source
		{
			Position color{};
			float radius = 0, emitterRadius = 0, fade = 1;
			uint32_t unifiedCount = 1;
		};
		const auto convert = [](const auto& sources) {
			std::vector<Record> result;
			result.reserve(sources.size());
			for (const auto& source : sources) { Record record; static_cast<Source&>(record) = source; result.push_back(record); }
			return result;
		};
		const auto& s = publication.signature;
		const auto prepared = convert(s.prepared), runtime = convert(s.runtime);
		(void)DX12Native::ConsolidateFullShadowLights<Record>(prepared, runtime, s.settings.unify, s.settings.exclude,
			s.settings.additive, &publication.grouping);
	}
}
