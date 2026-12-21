#pragma once
#include "SnowSurveyLayout.h"
#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>
#include <unordered_map>
#include <vector>

namespace ElevatedSnow
{
	constexpr float surveyStep = 20.f;
	constexpr float maxStepSeconds = .1f;
	constexpr float fullTurn = 2.f * std::numbers::pi_v<float>;
	constexpr unsigned deckCount = 2, patchDeck = 0, lipDeck = 1;
	struct Source
	{
		Sample sample;
		float seen;
	};
	struct Cache
	{
		static constexpr float lifetime = 5.f;
		static constexpr float resetDistance = 900.f, radius = 1600.f;
		static constexpr unsigned capacity = 8192;
		static constexpr float unsetTime = -10.f;
		std::unordered_map<std::uint64_t, Source> locations;
		std::vector<Source> deck[deckCount];
		unsigned revision = 0;
		float last = unsetTime, px = 0, py = 0;
		int spacing = 0;
		float stepUnits = surveyStep;
		void clear()
		{
			locations.clear();
			deck[patchDeck].clear();
			deck[lipDeck].clear();
			last = unsetTime;
			++revision;
		}
		static std::uint64_t key(const Sample& s)
		{
			return (std::uint64_t(std::uint32_t(std::lround(s.x))) << 32) | std::uint32_t(std::lround(s.y));
		}
		static bool support(const Sample* data, unsigned i, float step)
		{
			int x = int(i % widthInSamples), y = int(i / widthInSamples);
			constexpr float heightTolerance = 3.f, diagonalSlope = 2.2f, axialSlope = 1.6f;
			constexpr int minNeighbours = 3;
			int neighbours = 0;
			bool hasX = false, hasY = false;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++) {
					if ((!dx && !dy) || x + dx < 0 || x + dx >= widthInSamples || y + dy < 0 || y + dy >= widthInSamples)
						continue;
					const auto& n = data[int(i) + widthInSamples * dy + dx];
					if (!n.isSnow() || std::abs(n.z - data[i].z) > heightTolerance + step * (dx && dy ? diagonalSlope : axialSlope))
						continue;
					++neighbours;
					hasX |= dy == 0;
					hasY |= dx == 0;
				}
			return neighbours >= minNeighbours && hasX && hasY;
		}
		void refresh(const Sample* data, float now, float step, int stride, float x, float y)
		{
			if (spacing != stride || now < last || std::hypot(px - x, py - y) > resetDistance)
				clear();
			spacing = stride;
			stepUnits = step;
			px = x;
			py = y;
			last = now;
			std::erase_if(locations, [&](const auto& pair) {
				const auto& s = pair.second;
				return now - s.seen >= lifetime || std::abs(s.sample.x - x) > radius || std::abs(s.sample.y - y) > radius;
			});
			for (unsigned i = 0; i < count; i++) {
				const auto& r = data[i];
				if (r.kind < noLand || r.kind == offScreen || r.kind == depthMismatch || !std::isfinite(r.x + r.y + r.z))
					continue;
				if (!r.isSnow()) {
					if (!locations.empty())
						locations.erase(key(r));
					continue;
				}
				if (!support(data, i, step)) {
					continue;
				}
				auto id = key(r);
				if (locations.size() < capacity || locations.contains(id))
					locations[id] = { r, now };
			}
			deck[patchDeck].clear();
			deck[lipDeck].clear();
			for (const auto& entry : locations) {
				const auto& s = entry.second;
				deck[s.sample.kind == snowLip ? lipDeck : patchDeck].push_back(s);
			}
		}
	};
	inline float persistence(float age)
	{
		constexpr float fadePerSecond = .5f;
		return std::clamp((Cache::lifetime - age) * fadePerSecond, 0.f, 1.f);
	}
	// Stable scrambled walk across each deck. Visit every patch before repeating.
	// Fractional time is retained independently so one stream cannot take the other's share.
	struct Stream
	{
		float credit = 0;
		unsigned cursor = 0, stride = 1, size = 0;
		unsigned advance(float dt, float groupsPerSecond, unsigned n)
		{
			if (!n || groupsPerSecond <= 0) {
				*this = {};
				return 0;
			}
			if (n != size) {
				size = n;
				cursor %= size;
				constexpr float goldenRatioConjugate = .618034f;
				stride = std::max(1u, unsigned(float(n) * goldenRatioConjugate));
				while (std::gcd(stride, n) != 1) ++stride;
			}
			credit += std::clamp(dt, 0.f, maxStepSeconds) * groupsPerSecond;
			unsigned groups = unsigned(credit);
			credit -= float(groups);
			// Bound hitch recovery and leave the shared SSPP request queue available to other effects.
			constexpr unsigned maxGroupsPerFrame = 24;
			return std::min({ groups, maxGroupsPerFrame, n });
		}
		unsigned next()
		{
			auto i = cursor;
			cursor = (cursor + stride) % size;
			return i;
		}
	};
	struct Flow
	{
		static constexpr unsigned phaseCount = 2;
		Stream stream[deckCount];
		float phase[phaseCount]{};
		static constexpr float travelSpeed = 245.f;
		static constexpr float ax = .016f, ay = .009f, bx = .012f, by = .023f;
		void advect(float dt, float angle, float wind)
		{
			float travel = std::clamp(dt, 0.f, maxStepSeconds) * wind * travelSpeed;
			float x = travel * std::cos(angle), y = travel * std::sin(angle);
			phase[0] = std::remainder(phase[0] + ax * x + ay * y, fullTurn);
			phase[1] = std::remainder(phase[1] - bx * x + by * y, fullTurn);
		}
		float gust(float x, float y) const
		{
			constexpr float base = .68f, primaryWeight = .21f, secondaryWeight = .11f;
			float a = std::sin(ax * x + ay * y - phase[0]);
			float b = std::sin(-bx * x + by * y - phase[1]);
			return std::clamp(base + primaryWeight * a + secondaryWeight * b, 0.f, 1.f);
		}
	};
	inline float rate(float wind, float severity, float gain)
	{
		constexpr float base = .14f, windWeight = .42f, severityWeight = .44f;
		return gain * (base + windWeight * wind + severityWeight * severity);
	}
	// Area scales with the square of survey spacing, exposed length with its first power.
	inline float groupsPerSecond(bool lip, unsigned n, float step, float intensity)
	{
		constexpr float maxLipRate = 260.f, maxPatchRate = 230.f;
		constexpr float halfLipExtent = 40.f, halfPatchExtent = 260.f;
		const float scale = step / surveyStep;
		const float extent = float(n) * scale * (lip ? 1.f : scale);
		return intensity * (lip ? maxLipRate : maxPatchRate) * extent / (extent + (lip ? halfLipExtent : halfPatchExtent));
	}
	inline unsigned grains(bool lip, float severity)
	{
		constexpr unsigned lipGrains = 4u, patchGrains = 3u;
		constexpr float severityGrainGain = 2.f;
		return (lip ? lipGrains : patchGrains) + unsigned(std::lround(severityGrainGain * std::clamp(severity, 0.f, 1.f)));
	}
}
