#pragma once
#include <algorithm>
#include <cmath>
// Reference for the snowbank smoothing tests against SnowDeformationBlanketCS.
// Only filter the signed snow offset. Each undirected pair has equal and
// opposite weights, bounded by .24 per cardinal link.
namespace SnowBankTransition
{
	inline float ramp(float lo, float hi, float v)
	{
		const float t = std::clamp((v - lo) / (hi - lo), 0.f, 1.f);
		return t * t * (3.f - 2.f * t);
	}
	template <class Node>
	const Node* neighbour(const Node* grid, const Node& a, unsigned j)
	{
		constexpr int dx[] = { 1, -1, 0, 0, 1, -1, -1, 1 };
		constexpr int dy[] = { 0, 0, 1, -1, 1, -1, 1, -1 };
		if (!(a.links & (1u << j)))
			return nullptr;
		const int x = a.x + dx[j], y = a.y + dy[j];
		const auto& b = grid[(x & 255) + 256 * (y & 255)];
		return b.x == x && b.y == y && std::isfinite(b.delta) ? &b : nullptr;
	}
	template <class Node>
	float shoulder(const Node* grid, const Node& a, float amount, float shape)
	{
		if (amount <= 0 || a.reason || !a.links)
			return a.delta;
		float sum = 0;
		for (unsigned j = 0; j < 4; ++j) {
			auto b = neighbour(grid, a, j);
			if (!b || b->reason || !(b->links & (1u << (j ^ 1))))
				continue;
			const float d = b->delta - a.delta;
			const float low = (std::min)(a.edge, b->edge), high = (std::max)(a.edge, b->edge);
			const float crest = ramp(6, 10, (std::max)(a.delta, b->delta));
			const float inside = .13f + crest * (.11f * ramp(7, 10, std::abs(d)) - .13f);
			const float lee = ramp(.05f, .15f, -high);
			const float original = .22f - .16f * lee;
			const float refined = .24f + (inside - .24f) * lee;
			const float weight = ramp(.05f, .14f, -low) * (original + shape * (refined - original)) * (1 - ramp(.05f, .15f, high));
			sum += weight * ramp(1, 5, std::abs(d)) * d;
		}
		return a.delta + amount * sum;
	}
	// A second conservative pass rounds the bank shoulder before subdivision.
	// Use the same edge weight in both directions, protecting one/two-link crests.
	template <class Node>
	float rounded(const Node* grid, const Node& a, float amount, float shape, float finish)
	{
		const float h = shoulder(grid, a, amount, shape);
		if (finish <= 0 || amount <= 0 || shape <= 0 || a.reason || !a.links)
			return h;
		float sum = 0;
		for (unsigned j = 0; j < 4; ++j) {
			auto b = neighbour(grid, a, j);
			if (!b || b->reason || !(b->links & (1u << (j ^ 1))))
				continue;
			const float other = shoulder(grid, *b, amount, shape);
			const float d = other - h;
			const float low = (std::min)(a.edge, b->edge), high = (std::max)(a.edge, b->edge);
			const float shelter = ramp(.05f, .20f, -low) * (1 - ramp(.05f, .20f, high));
			const unsigned links = (d > 0 ? b->links : a.links) & 15u;
			const float ridge = (std::popcount(links) == 1 ? .96f : std::popcount(links) == 2 ? .71f :
																								.24f) *
			                    ramp(0, 7, (std::max)(h, other));
			const float weight = (.21f - .09f * ramp(.05f, .23f, -high)) * (1 - ridge * (.55f + .45f * ramp(.05f, .20f, -high)) * (1 - .76f * ramp(8, 13, std::abs(d))));
			const float steep = ramp(6, 10, std::abs(d)) * ramp(3, 8, (std::max)(h, other));
			const float mode = ramp(1, 2, finish);
			const float bank = ramp(-1, 1, (std::min)(h, other)) * ramp(.10f, .50f, -high);
			const float extra = mode * steep * bank * (std::popcount(links) == 1 ? .24f : 1.f);
			const float rim = (1 - ramp(.05f, .22f, -high)) * ramp(2, 5, std::abs(a.delta - b->delta));
			const float base = weight + (.24f - weight) * mode * rim;
			const float sheltered = shelter * (base + (.17f - base) * extra) * ramp(2, 8, std::abs(d)) * d;
			constexpr float windwardLimit = 1.f;
			const float windward = ramp(2, 3, finish) * ramp(.05f, .40f, low);
			const float slope = ramp(2, 6, (std::max)(h, other)) * ramp(6, 11, std::abs(d));
			const float transfer = std::clamp(.12f * d, -windwardLimit, windwardLimit);
			sum += sheltered + windward * slope * (std::popcount(links) == 1 ? .25f : 1.f) * transfer;
		}
		return h + (std::min)(1.f, finish) * amount * shape * sum;
	}
	template <class Node>
	float centreDelta(const Node* grid, const Node& n, float smoothing, float blend, float shape = 0, float finish = 0)
	{
		const float amount = smoothing * blend;
		const float h = rounded(grid, n, amount, shape, finish);
		float correction = 0;
		for (unsigned j = 0; j < 8; ++j) {
			if (auto b = neighbour(grid, n, j))
				correction += (rounded(grid, *b, amount, shape, finish) - h) * (j < 4 ? 6.f : 1.f);
		}
		return h + smoothing * correction / 64.f;
	}
}
