#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace DX12
{
	/** @brief Evaluates an alpha comparison against the threshold. */
	inline bool AlphaAccept(float a, float t, uint32_t compare)
	{
		switch (compare) {
		case 0:
			return true;
		case 1:
			return a < t;
		case 2:
			return a == t;
		case 3:
			return a <= t;
		case 4:
			return a > t;
		case 5:
			return a != t;
		case 6:
			return a >= t;
		default:
			return false;
		}
	}
	/** @brief Classifies an alpha range as fully accepted, rejected or mixed. */
	inline int AlphaRangeClass(float lo, float hi, float threshold, uint32_t compare)
	{
		if (compare == 2u || compare == 5u) {
			if (lo == hi)
				return AlphaAccept(lo, threshold, compare) ? 1 : -1;
			if (threshold < lo || threshold > hi)
				return compare == 5u ? 1 : -1;
			return 0;
		}
		const bool a = AlphaAccept(lo, threshold, compare), b = AlphaAccept(hi, threshold, compare);
		return a == b ? (a ? 1 : -1) : 0;
	}

	/** @brief Keeps baked shapes a refresh still asks for in place until they are baked again; returns how many. */
	template <class Shapes, class Inputs>
	size_t CarryBakedShapes(Shapes& shapes, const Shapes& previous, const Inputs& inputs)
	{
		std::unordered_map<uint64_t, const typename Inputs::value_type*> wanted;
		wanted.reserve(inputs.size());
		for (const auto& input : inputs)
			wanted.try_emplace(input.identity, &input);
		const size_t before = shapes.size();
		for (const auto& shape : previous) {
			if (!shape || !shape->alphaBaked)
				continue;
			const auto found = wanted.find(shape->identity);
			if (found != wanted.end() && found->second->source == shape->source && found->second->transform == shape->transform)
				shapes.push_back(shape);
		}
		return shapes.size() - before;
	}

	/** @brief Swaps the baked shapes of the processed inputs for their new bakes; returns how many old ones left. */
	template <class Shapes, class Inputs>
	size_t ReplaceBakedShapes(Shapes& shapes, const Shapes& baked, const Inputs& processed)
	{
		std::unordered_set<uint64_t> done;
		done.reserve(processed.size());
		for (const auto& input : processed)
			done.insert(input.identity);
		const size_t removed = std::erase_if(shapes, [&](const auto& shape) {
			return shape && shape->alphaBaked && done.contains(shape->identity);
		});
		shapes.insert(shapes.end(), baked.begin(), baked.end());
		return removed;
	}

	/** @brief Longest texture side worth decoding; baking resolves 1/128 of a texture, eight texels at this size. */
	inline constexpr size_t kAlphaBakeTextureSize = 1024;

	/** @brief Returns the largest mip level that fits the baking size, or the smallest one a texture has. */
	constexpr size_t AlphaBakeMip(size_t width, size_t height, size_t levels)
	{
		size_t mip = 0;
		while (mip + 1 < levels && (std::max(width, height) >> mip) > kAlphaBakeTextureSize)
			++mip;
		return mip;
	}
}
