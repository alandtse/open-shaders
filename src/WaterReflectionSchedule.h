#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <optional>

struct WaterReflectionSchedule
{
	struct Draw
	{
		int faceMask;
		bool arg3;
		bool clearScenes;
		bool arg5;
	};

	/** @brief Start a relocated capture with the ground used for cloud lighting. */
	void RestartAtGround() { nextFace = faceOrder.size() - 1; }

	/** Draw one face for the native two-call update and preserve other batch sizes. */
	template <class Render>
	void Submit(Draw draw, Render&& render)
	{
		const bool first = !inBatch;
		inBatch = !draw.clearScenes;
		if (first && inBatch && IsSingleFace(draw.faceMask)) {
			pending = draw;
			return;
		}
		if (pending) {
			const auto held = *pending;
			pending.reset();
			if (draw.clearScenes && IsSingleFace(draw.faceMask)) {
				draw.faceMask = 1 << faceOrder[nextFace];
				nextFace = (nextFace + 1) % faceOrder.size();
			} else {
				render(held);
			}
		}
		render(draw);
	}

private:
	static constexpr std::array faceOrder{ 0, 1, 4, 2, 3, 5 };
	static constexpr bool IsSingleFace(int mask)
	{
		const auto bits = static_cast<unsigned int>(mask);
		return bits < (1u << faceOrder.size()) && std::has_single_bit(bits);
	}
	std::size_t nextFace = 0;
	std::optional<Draw> pending;
	bool inBatch = false;
};
