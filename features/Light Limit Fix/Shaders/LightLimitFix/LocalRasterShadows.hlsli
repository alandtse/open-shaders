// Bilinear-weighted compare (one Gather, fractional-texel lerp) so a lone tap
// has smooth edges instead of a four-step box.
float BilinearCompare(float4 samples, float receiverDepth, float2 weight)
{
	float4 lit = float4(samples > receiverDepth);
	float2 rows = mad(lit.zy - lit.wx, weight.x, lit.wx);
	return mad(rows.y - rows.x, weight.y, rows.x);
}

// Gather coordinate of the 2x2 footprint bilinear filtering reads around uv.
float2 BilinearGatherUV(float2 uv, float2 size, out float2 weight)
{
	float2 texelPosition = mad(uv, size, -0.5);
	weight = frac(texelPosition);
	return (floor(texelPosition) + 1.0) / size;
}

#if !defined(NATIVE_LLF)
// Gather's 2x2 footprint half-extent plus filter margin, in texels; sets
// how far inside the tile edge taps are clamped.
static const float TileGuardTexels = 1.5;
// Leaves the clamp of a full slice without effect.
static const float UnclampedTapGuard = -1e30;

// Rasterized tile scale for a slot (VariableResolutionTiles): the content
// occupies the corner-anchored [0, scale]^2 sub-rect of its slice. <= 0 or
// > 1 means full slice -- the sentinel keeps zero-filled slots and
// mixed-build DLLs on vanilla sampling.
float GetTileScale(ShadowLightData shadowLightData)
{
	float scale = shadowLightData.ShadowLightParam.w;
	return (scale <= 0.0 || scale > 1.0) ? 1.0 : scale;
}

/// Where every tap of the light in hand is read. Not handed on: without the optimizer each parameter is copied for each call.
static struct
{
	uint Slice;
	bool UseAtlas;
	float2 Size;     // Of the texture, in texels
	float4 Rect;     // Full-slice UV to the texture's: xy = scale, zw = offset
	float2 ClampLo;  // The tile, less the guard
	float2 ClampHi;
	bool IsParaboloid;
	bool IsDualParaboloid;  // Two stacked in the slice (omni: upper in y of [0,0.5], lower in [0.5,1]), else one that fills it (hemi)
	float4 ToParaboloid;    // Full-slice UV to the units of its own paraboloid: xy = scale, zw = offset
	float RimRadius;        // In those units: the guard, in texels of the tile's coarser axis, short of the edge the paraboloid pass rasterizes to
	float PCFRadius;        // In full-slice UV
} Tap;

// Finds, once per light, how its taps are read: GetDimensions and the divide
// are loop-invariant, and hoisting them must not depend on the optimizer.
void FindTile(uint shadowIndex, float lightKind, float4 atlasRect, float tileScale)
{
	Tap.Slice = shadowIndex;
	Tap.IsParaboloid = lightKind != 0.0;
	Tap.IsDualParaboloid = lightKind == 2.0;
	Tap.UseAtlas = atlasRect.x > 0.0;
	float slices;
	[branch] if (Tap.UseAtlas)
		ShadowAtlasTex.GetDimensions(Tap.Size.x, Tap.Size.y);
	else ShadowMaps.GetDimensions(Tap.Size.x, Tap.Size.y, slices);
	Tap.Rect = Tap.UseAtlas ? atlasRect : float4(tileScale, tileScale, 0.0, 0.0);
	// Clamping a guard band inside the tile keeps Gather off the unrasterized rest of the slice, which
	// reads as fully lit. Full-slice slots pass through untouched to keep vanilla edge behavior.
	const float2 guard = Tap.UseAtlas || tileScale < 1.0 ? TileGuardTexels / Tap.Size : UnclampedTapGuard;
	Tap.ClampLo = Tap.Rect.zw + guard;
	Tap.ClampHi = Tap.Rect.zw + Tap.Rect.xy - guard;
	Tap.RimRadius = 1.0 - (Tap.IsDualParaboloid ? 4.0 : 2.0) * TileGuardTexels / max(Tap.Size.y * Tap.Rect.y, 1.0);
}

// Where a tap at a full-slice UV is read in either storage.
float2 GetTapUV(float2 uv)
{
	[branch] if (Tap.IsParaboloid)
	{
		// Pulls it back inside its own paraboloid: past the rim the map holds no depth and reads
		// as lit, which lightens every shadow along the seam between the two halves.
		const float2 q = mad(uv, Tap.ToParaboloid.xy, Tap.ToParaboloid.zw);
		const float q2 = dot(q, q);
		[branch] if (q2 > Tap.RimRadius * Tap.RimRadius)
			uv = mad(q, (Tap.RimRadius * rsqrt(q2) - 1.0) / Tap.ToParaboloid.xy, uv);
	}
	return clamp(mad(uv, Tap.Rect.xy, Tap.Rect.zw), Tap.ClampLo, Tap.ClampHi);
}

float4 GatherShadow(float2 tapUV, bool useAtlas)
{
	float4 samples;
	[branch] if (useAtlas)
		samples = ShadowAtlasTex.GatherRed(LinearSampler, tapUV);
	else samples = ShadowMaps.GatherRed(LinearSampler, float3(tapUV, Tap.Slice));
	return samples;
}

float SampleShadowTaps(float2 uv, float depth, float2x2 rotationMatrix, bool useAtlas)
{
	float shadow = 0.0;
	// Dynamic loop instead of unrolling this branchy tap body 8x: measured ~3x faster on the GPU
	// and ~29% faster to compile at /O3 than the unrolled version.
	[loop] for (int i = 0; i < 8; i++)
	{
		const float2 offset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix) * Tap.PCFRadius;
		shadow += dot(float4(GatherShadow(GetTapUV(uv + offset), useAtlas) > depth), 0.25);
	}
	return shadow / 8.0;
}

// sampleCount: 1 = one bilinear tap at the center, anything else = the 8-tap rotated kernel.
float SampleShadow(float2 uv, float depth, float2x2 rotationMatrix, uint sampleCount)
{
	float shadow;
	[branch] if (sampleCount <= 1)
	{
		float2 weight;
		const float2 tapUV = BilinearGatherUV(GetTapUV(uv), Tap.Size, weight);
		shadow = BilinearCompare(GatherShadow(tapUV, Tap.UseAtlas), depth, weight);
	}
	else
	{
		[branch] if (Tap.UseAtlas)
			shadow = SampleShadowTaps(uv, depth, rotationMatrix, true);
		else shadow = SampleShadowTaps(uv, depth, rotationMatrix, false);
	}
	return shadow;
}

// In full-slice paraboloid UV like PCFRadius2D: GetTapUV scales it into the tile, so it spans the same angle on every tile class.
static const float SoftShadowSearchRadius = 0.012;
static const float SoftShadowMaxRadius = 0.03;
static const float ParaboloidUVPerRadian = 0.25;

// PCF radius for a contact-hardened edge: wider the farther the receiver lies behind the blockers in front of it,
// for a light whose source radius is sourceRadius of its range; the stock radius when the search finds no blocker.
float GetParaboloidSoftRadius(float2 uv, float depth, float sourceRadius, float2x2 rotationMatrix)
{
	float4 depths = GatherShadow(GetTapUV(uv), Tap.UseAtlas);
	float4 blocks = float4(depths < depth);
	float blockerSum = dot(depths, blocks);
	float blockerCount = dot(blocks, 1.0);
	[loop] for (int i = 0; i < 8; i++)
	{
		depths = GatherShadow(GetTapUV(uv + mul(Random::SpiralSampleOffsets8[i], rotationMatrix) * SoftShadowSearchRadius), Tap.UseAtlas);
		blocks = float4(depths < depth);
		blockerSum += dot(depths, blocks);
		blockerCount += dot(blocks, 1.0);
	}
	float radius = PCFRadius2D;
	[branch] if (blockerCount >= 1.0)
	{
		const float blockerDepth = max(blockerSum / blockerCount, 1e-4);
		const float penumbraAngle = SharedData::lightLimitFixSettings.SoftShadowScale * sourceRadius * (depth - blockerDepth) / (blockerDepth * max(depth, 1e-4));
		radius = clamp(penumbraAngle * ParaboloidUVPerRadian, PCFRadius2D, SoftShadowMaxRadius);
	}
	return radius;
}

/// Full-slice UV and depth of a position in an omnidirectional light's or a hemisphere's map.
float3 GetParaboloidTap(bool lowerHalf, float radius, float3 positionLS)
{
	// ShadowLightParam.x:
	//   0 = spot/frustum (handled in GetShadowLightShadow before reaching here)
	//   1 = hemisphere   — engine renders ONE paraboloid filling the slice
	//   2 = omnidirectional (dual paraboloid) — TWO paraboloids stacked in slice
	//
	// Verified against kSHADOWMAPS slice contents in RenderDoc: hemi slices show
	// a single continuous depth gradient across y=0.5 with no seam, while omni
	// slices show two distinct paraboloid renderings stacked. Treating hemi
	// like omni applies a Y-axis compression / mirror that visibly distorts
	// (the "inverted or rotated 90°" symptom).
	const float far = length(positionLS);
	float2 sampleUV = mad(positionLS.xy / (positionLS.z + (lowerHalf ? -far : far)), 0.5, 0.5);

	// Y compression only applies to omni's dual layout. Hemi fills the whole
	// slice so its sampleUV.y stays in [0, 1] directly.
	if (Tap.IsDualParaboloid)
		sampleUV.y = lowerHalf ? 1.0 - 0.5 * sampleUV.y : 0.5 * sampleUV.y;

	return float3(sampleUV, saturate(far / radius));
}

/// A spotlight's falloff toward the edge of its cone at a position in its shadow projection, divided by w: 1 on its axis, 0 at the edge and outside.
float GetSpotlightFalloff(float2 positionLS)
{
	return saturate(1.0 - dot(positionLS, positionLS));
}

// Single-assignment of hasCoverage at function entry keeps FXC's flow
// analyser quiet: prior versions used an early-return overflow guard
// that wrote hasCoverage on two paths, which tripped X4000 "potentially
// uninitialized" warnings at the post-merge point across 360 permutations
// (both `out` and `inout` signatures hit the same false positive).
//
// Overflow handling: `shadowIndex >= ShadowMapSlots` can occur transiently
// when a light was promoted to shadow on a frame where the texture-array
// allocation hadn't extended to cover it yet. StructuredBuffer reads beyond
// declared bounds return zero per the D3D11 spec, so the Shadows[shadowIndex]
// read is safe -- it falls into the `ShadowLightParam.y == 0` branch below
// and returns 1.0. The `hasCoverage` flag tells the caller whether the
// sample was real, so suppression still works correctly upstream.
float GetShadowLightShadow(uint shadowIndex, float3 worldPositionWS, float2x2 rotationMatrix, uint sampleCount, float sourceRadius, out bool hasCoverage)
{
	hasCoverage = shadowIndex < SharedData::lightLimitFixSettings.ShadowMapSlots;

	ShadowLightData shadowLightData = Shadows[shadowIndex];

	float result = 1.0;
	[branch] if (shadowLightData.ShadowLightParam.y <= 0.0)
	{
		result = shadowLightData.ShadowLightParam.y == 0.0 ? 1.0 : 0.0;
	}
	else
	{
		float4 positionLS = mul(shadowLightData.ShadowProj, float4(worldPositionWS, 1.0));
		const float tileScale = GetTileScale(shadowLightData);
		FindTile(shadowIndex, shadowLightData.ShadowLightParam.x, shadowLightData.AtlasRect, tileScale);
		const bool lowerHalf = positionLS.z < 0.0;
		positionLS.xyz /= positionLS.w;

		float3 tap = float3(mad(positionLS.xy, 0.5, 0.5), positionLS.z);
		[branch] if (Tap.IsParaboloid)
			tap = GetParaboloidTap(lowerHalf, shadowLightData.ShadowLightParam.y, positionLS.xyz);
		const bool isLowerMap = Tap.IsDualParaboloid && tap.y >= 0.5;
		Tap.ToParaboloid = float4(2.0, Tap.IsDualParaboloid ? (isLowerMap ? -4.0 : 4.0) : 2.0, -1.0, isLowerMap ? 3.0 : -1.0);

		// Hemi only renders the +Z paraboloid; behind the light there is no shadow data. Staying at 1.0
		// (fully lit) lets the light's own attenuation handle falloff there.
		[branch] if (!Tap.IsParaboloid || Tap.IsDualParaboloid || !lowerHalf)
		{
			// Texel world size grows by 1/scale on reduced tiles; scale the
			// depth bias with it or small classes show acne.
			tap.z -= shadowLightData.ShadowLightParam.z / tileScale;
			Tap.PCFRadius = PCFRadius2D;
			[branch] if (Tap.IsParaboloid && sourceRadius > 0.0 && SharedData::lightLimitFixSettings.SoftShadowScale > 0.0 && sampleCount > 1)
				Tap.PCFRadius = GetParaboloidSoftRadius(tap.xy, tap.z, sourceRadius / shadowLightData.ShadowLightParam.y, rotationMatrix);
			result = SampleShadow(tap.xy, tap.z, rotationMatrix, sampleCount);
		}

		// Spotlight shadows define the light's footprint and must not fade toward fully lit. Others ease in
		// after this caster first gained a shadow slot instead of popping on a light already visible.
		result = Tap.IsParaboloid ? lerp(1.0, result, shadowLightData.FadeParam.x) : result * GetSpotlightFalloff(positionLS.xy);
	}
	return result;
}

float GetShadowLightShadow(uint shadowIndex, float3 worldPositionWS, float2x2 rotationMatrix, uint sampleCount, out bool hasCoverage)
{
	return GetShadowLightShadow(shadowIndex, worldPositionWS, rotationMatrix, sampleCount, 0.0, hasCoverage);
}

float GetShadowLightShadow(uint shadowIndex, float3 worldPositionWS, float2x2 rotationMatrix, out bool hasCoverage)
{
	return GetShadowLightShadow(shadowIndex, worldPositionWS, rotationMatrix, 8u, 0.0, hasCoverage);
}

/// Where a shadow light reaches when its shadow map is not sampled: 0 for a suppressed light and outside a spotlight's cone, else 1.
float GetShadowLightFootprint(uint shadowIndex, float3 worldPositionWS)
{
	ShadowLightData shadowLightData = Shadows[shadowIndex];
	if (shadowLightData.ShadowLightParam.y < 0)
		return 0.0;
	if (shadowLightData.ShadowLightParam.x != 0 || shadowLightData.ShadowLightParam.y == 0)
		return 1.0;
	float4 positionLS = mul(shadowLightData.ShadowProj, float4(worldPositionWS, 1));
	return positionLS.w > 0 ? GetSpotlightFalloff(positionLS.xy / positionLS.w) : 0.0;
}
#endif
