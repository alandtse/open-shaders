#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Util
{
	/** @brief Pixel rectangle with an inclusive minimum and an exclusive maximum. */
	struct ScreenRect
	{
		uint32_t left = 0;
		uint32_t top = 0;
		uint32_t right = 0;
		uint32_t bottom = 0;

		[[nodiscard]] bool Empty() const { return right <= left || bottom <= top; }
		[[nodiscard]] uint32_t Width() const { return right - left; }
		[[nodiscard]] uint32_t Height() const { return bottom - top; }
		/** @brief Grows to also cover a rectangle; empty rectangles are ignored. */
		void Include(const ScreenRect& a_other)
		{
			if (a_other.Empty())
				return;
			if (Empty()) {
				*this = a_other;
				return;
			}
			left = std::min(left, a_other.left);
			top = std::min(top, a_other.top);
			right = std::max(right, a_other.right);
			bottom = std::max(bottom, a_other.bottom);
		}
	};

	/**
	 * @brief Moves a rectangle from one eye's own view into the side-by-side target and clips it to that eye.
	 * @param a_eyeRect Rectangle relative to the eye's own view.
	 * @param a_eyeWidth Width of one eye in pixels; a fractional width keeps its floor as the eye stride.
	 * @param a_targetWidth Width of the whole target in pixels; the last eye extends to its ceiling.
	 * @param a_eye Index of the eye the rectangle belongs to.
	 * @param a_eyeCount Number of eyes sharing the target.
	 * @return The rectangle in target pixels, empty when nothing is left inside the eye.
	 */
	[[nodiscard]] inline ScreenRect PlaceRectInEye(ScreenRect a_eyeRect, float a_eyeWidth, float a_targetWidth, uint32_t a_eye, uint32_t a_eyeCount)
	{
		const auto stride = static_cast<uint32_t>(std::floor(a_eyeWidth));
		const uint32_t eyeStart = stride * a_eye;
		const uint32_t eyeEnd = a_eye + 1 == a_eyeCount ? static_cast<uint32_t>(std::ceil(a_targetWidth)) : stride * (a_eye + 1);
		a_eyeRect.left += eyeStart;
		a_eyeRect.right = std::min(a_eyeRect.right + eyeStart, eyeEnd);
		if (a_eyeRect.Empty())
			return {};
		return a_eyeRect;
	}

	/**
	 * @brief Pixels a screen-space blur reaches outside a projected bound.
	 * @param a_kernelRange Kernel extent in blur-radius units.
	 * @param a_blurRadius Blur radius in packed-target UV units.
	 * @param a_eyeCount Number of eyes sharing the target; each stretches horizontal UV reach.
	 * @param a_eyeWidth Width of one eye in pixels.
	 * @param a_eyeHeight Height of one eye in pixels.
	 * @return The padding for the larger of the horizontal and vertical reach.
	 */
	[[nodiscard]] inline float BlurReachPadding(float a_kernelRange, float a_blurRadius, uint32_t a_eyeCount, float a_eyeWidth, float a_eyeHeight)
	{
		const float reachScale = std::max(static_cast<float>(a_eyeCount), a_eyeHeight / a_eyeWidth);
		return 2.0f * a_kernelRange * a_blurRadius * reachScale;
	}
}
