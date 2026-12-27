#ifndef SSPP_FLAME_CARD_MATH_INCLUDED
#define SSPP_FLAME_CARD_MATH_INCLUDED

#include "Common/Math.hlsli"

namespace FlameCards
{
	static const float kMaximumOpacity = 0.995f;

	/// Place of a picture corner on its card, x right and y up, after the game's clockwise rotation.
	float2 TurnCorner(float2 corner, float2 turn)
	{
		return float2(turn.x * corner.x + turn.y * corner.y, turn.x * corner.y - turn.y * corner.x);
	}

	/// Texture coordinate of a picture corner in its frame of an animation sheet; the frame is left edge, width, top edge, height.
	float2 PictureUV(float2 corner, float4 frame)
	{
		return frame.xz + (float2(corner.x, -corner.y) * 0.5f + 0.5f) * frame.yw;
	}

	/// Shares of three perpendicular cards in one flame, from the cosines between the view ray and their normals.
	/// Cards seen edge-on vanish, and the shares make up for the narrowing of the others, so a flame is as bright from every side.
	float3 CardShares(float3 cosines)
	{
		const float3 squares = cosines * cosines;
		const float3 fourth = squares * squares;
		return fourth / max(dot(fourth, abs(cosines)), EPSILON_DIVISION);
	}

	/// Opacity a card needs so that several cards with these shares cover the scene, or when additive light it, like one sprite.
	float CardOpacity(float opacity, float share, bool additive)
	{
		return additive ? opacity * share : 1.0f - pow(1.0f - clamp(opacity, 0.0f, kMaximumOpacity), share);
	}
}

#endif
