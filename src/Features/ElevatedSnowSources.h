#pragma once
#include "SnowSurveyLayout.h"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <unordered_map>
#include <vector>

namespace ElevatedSnow
{
	struct Source
	{
		Sample sample;
		float seen;
	};
	struct Cache
	{
		static constexpr float lifetime = 5.f;
		std::unordered_map<std::uint64_t, Source> locations;
		std::vector<Source> deck[2];
		unsigned isolated = 0, retained = 0, revision = 0;
		float last = -10, px = 0, py = 0;
		int spacing = 0;
		float stepUnits = 20;
		void clear()
		{
			locations.clear();
			deck[0].clear();
			deck[1].clear();
			isolated = retained = 0;
			last = -10;
			++revision;
		}
		static std::uint64_t key(const Sample& s)
		{
			return (std::uint64_t(std::uint32_t(std::lround(s.x))) << 32) | std::uint32_t(std::lround(s.y));
		}
		static bool support(const Sample* data, unsigned i, float step)
		{
			int x = int(i % 128), y = int(i / 128);
			int neighbours = 0;
			bool hasX = false, hasY = false;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++) {
					if ((!dx && !dy) || x + dx < 0 || x + dx >= 128 || y + dy < 0 || y + dy >= 128)
						continue;
					const auto& n = data[int(i) + 128 * dy + dx];
					if ((n.kind != 10 && n.kind != 11) || std::abs(n.z - data[i].z) > 3.f + step * (dx && dy ? 2.2f : 1.6f))
						continue;
					++neighbours;
					hasX |= dy == 0;
					hasY |= dx == 0;
				}
			return neighbours >= 3 && hasX && hasY;
		}
		void refresh(const Sample* data, float now, float step, int stride, float x, float y)
		{
			if (spacing != stride || now < last || std::hypot(px - x, py - y) > 900.f)
				clear();
			spacing = stride;
			stepUnits = step;
			px = x;
			py = y;
			last = now;
			isolated = retained = 0;
			std::erase_if(locations, [&](const auto& pair) {
				const auto& s = pair.second;
				return now - s.seen >= lifetime || std::abs(s.sample.x - x) > 1600 || std::abs(s.sample.y - y) > 1600;
			});
			for (unsigned i = 0; i < count; i++) {
				const auto& r = data[i];
				if (r.kind < 2 || r.kind == 5 || r.kind == 6 || !std::isfinite(r.x + r.y + r.z))
					continue;
				if (r.kind != 10 && r.kind != 11) {
					if (!locations.empty())
						locations.erase(key(r));
					continue;
				}
				if (!support(data, i, step)) {
					++isolated;
					continue;
				}
				auto id = key(r);
				if (locations.size() < 8192 || locations.contains(id))
					locations[id] = { r, now };
			}
			deck[0].clear();
			deck[1].clear();
			for (const auto& entry : locations) {
				const auto& s = entry.second;
				if (s.seen < now)
					++retained;
				deck[s.sample.kind == 11].push_back(s);
			}
		}
	};
	inline float persistence(float age)
	{
		return std::clamp((Cache::lifetime - age) * .5f, 0.f, 1.f);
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
				stride = std::max(1u, unsigned(float(n) * .618034f));
				while (std::gcd(stride, n) != 1) ++stride;
			}
			credit += std::clamp(dt, 0.f, .1f) * groupsPerSecond;
			unsigned groups = unsigned(credit);
			credit -= float(groups);
			// Bound hitch recovery and leave the shared SSPP request queue available to other effects.
			return std::min({ groups, 24u, n });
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
		Stream stream[2];
		float phase[2]{}, rates[2]{};
		void advect(float dt, float angle, float wind)
		{
			float travel = std::clamp(dt, 0.f, .1f) * wind * 245.f;
			float x = travel * std::cos(angle), y = travel * std::sin(angle);
			phase[0] = std::remainder(phase[0] + .016f * x + .009f * y, 6.2831853f);
			phase[1] = std::remainder(phase[1] - .012f * x + .023f * y, 6.2831853f);
		}
		float gust(float x, float y) const
		{
			float a = std::sin(.016f * x + .009f * y - phase[0]);
			float b = std::sin(-.012f * x + .023f * y - phase[1]);
			return std::clamp(.68f + .21f * a + .11f * b, 0.f, 1.f);
		}
	};
	inline float rate(float wind, float severity, float gain)
	{
		return gain * (.14f + .42f * wind + .44f * severity);
	}
	// Area scales with the square of survey spacing, exposed length with its first power.
	inline float groupsPerSecond(bool lip, unsigned n, float step, float intensity)
	{
		const float scale = step / 20.f;
		const float extent = float(n) * scale * (lip ? 1.f : scale);
		return intensity * (lip ? 260.f : 230.f) * extent / (extent + (lip ? 40.f : 260.f));
	}
	inline unsigned grains(bool lip, float severity)
	{
		return (lip ? 4u : 3u) + unsigned(std::lround(2.f * std::clamp(severity, 0.f, 1.f)));
	}
}
