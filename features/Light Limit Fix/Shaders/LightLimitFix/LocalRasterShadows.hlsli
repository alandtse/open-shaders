	float SampleShadowGather(uint shadowIndex, float2 uv, float receiverDepth)
	{
		float4 samples = ShadowMaps.GatherRed(LinearSampler, float3(uv, shadowIndex));
		return dot(float4(samples > receiverDepth), 0.25);
	}

	// Atlas tap: uv already transformed and clamped into the tile.
	float SampleShadowGatherAtlas(float2 uv, float receiverDepth)
	{
		float4 samples = ShadowAtlasTex.GatherRed(LinearSampler, uv);
		return dot(float4(samples > receiverDepth), 0.25);
	}

	// Gather's 2x2 footprint half-extent plus filter margin, in texels; sets
	// how far inside the tile edge taps are clamped.
	static const float TileGuardTexels = 1.5;

	// Precomputes the atlas-space clamp band (tile inset by the guard) once
	// per light; loop-invariant like GetTileClamp.
	void GetAtlasClamp(float4 atlasRect, out float2 clampLo, out float2 clampHi)
	{
		float width, height;
		ShadowAtlasTex.GetDimensions(width, height);
		float2 guard = TileGuardTexels / float2(width, height);
		clampLo = atlasRect.zw + guard;
		clampHi = atlasRect.zw + atlasRect.xy - guard;
	}

	// Full-slice UV -> clamped atlas UV for a tile.
	float2 AtlasUV(float2 uv, float4 atlasRect, float2 clampLo, float2 clampHi)
	{
		return clamp(atlasRect.zw + uv * atlasRect.xy, clampLo, clampHi);
	}

	// Rasterized tile scale for a slot (VariableResolutionTiles): the content
	// occupies the corner-anchored [0, scale]^2 sub-rect of its slice. <= 0 or
	// > 1 means full slice -- the sentinel keeps zero-filled slots and
	// mixed-build DLLs on vanilla sampling.
	float GetTileScale(ShadowLightData shadowLightData)
	{
		float scale = shadowLightData.ShadowLightParam.w;
		return (scale <= 0.0 || scale > 1.0) ? 1.0 : scale;
	}

	// Precomputes the tile clamp band once per light. GetDimensions and the
	// divide are loop-invariant; hoisting them out of the unrolled PCF taps
	// must not depend on the optimizer.
	void GetTileClamp(float tileScale, out float clampLo, out float clampHi)
	{
		clampLo = 0.0;
		clampHi = 1.0;
		if (tileScale < 1.0) {
			float width, height, slices;
			ShadowMaps.GetDimensions(width, height, slices);
			clampLo = TileGuardTexels / width;
			clampHi = tileScale - clampLo;
		}
	}

	// Map a full-slice UV into the tile, clamping the tap a guard band inside
	// the tile so Gather never reads the unrasterized rest of the slice
	// (far-plane clear reads as fully lit). Full-slice slots pass through
	// untouched to keep vanilla edge behavior.
	float2 TileUV(float2 uv, float tileScale, float clampLo, float clampHi)
	{
		return (tileScale < 1.0) ? clamp(uv * tileScale, clampLo, clampHi) : uv;
	}

	// Loop-invariant clamp band for the PCF taps of one light, for either
	// storage (atlas tile or corner-anchored array sub-rect).
	void GetShadowTapClamp(bool useAtlas, float4 atlasRect, float tileScale, out float2 clampLo, out float2 clampHi)
	{
		if (useAtlas) {
			GetAtlasClamp(atlasRect, clampLo, clampHi);
		} else {
			float lo, hi;
			GetTileClamp(tileScale, lo, hi);
			clampLo = lo;
			clampHi = hi;
		}
	}

	// One PCF tap through either storage; uv is full-slice space.
	float SampleShadowTap(uint shadowIndex, float2 uv, float depth, bool useAtlas, float4 atlasRect, float tileScale, float2 clampLo, float2 clampHi)
	{
		float shadow;
		[branch] if (useAtlas)
			shadow = SampleShadowGatherAtlas(AtlasUV(uv, atlasRect, clampLo, clampHi), depth);
		else shadow = SampleShadowGather(shadowIndex, TileUV(uv, tileScale, clampLo.x, clampHi.x), depth);
		return shadow;
	}

	// The four stored depths around a tap through either storage; uv is full-slice space.
	float4 GatherShadowDepths(uint shadowIndex, float2 uv, bool useAtlas, float4 atlasRect, float tileScale, float2 clampLo, float2 clampHi)
	{
		float4 depths;
		[branch] if (useAtlas)
			depths = ShadowAtlasTex.GatherRed(LinearSampler, AtlasUV(uv, atlasRect, clampLo, clampHi));
		else depths = ShadowMaps.GatherRed(LinearSampler, float3(TileUV(uv, tileScale, clampLo.x, clampHi.x), shadowIndex));
		return depths;
	}

	// Bilinear-weighted compare (one Gather, fractional-texel lerp) so a lone tap
	// has smooth edges instead of the four-step box of SampleShadowGather.
	float BilinearCompare(float4 samples, float receiverDepth, float2 weight)
	{
		float4 lit = float4(samples > receiverDepth);
		return lerp(lerp(lit.w, lit.z, weight.x), lerp(lit.x, lit.y, weight.x), weight.y);
	}

	// Single smooth tap through either storage; uv is full-slice space.
	float SampleShadowTapBilinear(uint shadowIndex, float2 uv, float depth, bool useAtlas, float4 atlasRect, float tileScale, float2 clampLo, float2 clampHi)
	{
		float width, height, slices;
		float2 tapUV;
		float4 samples;
		float2 texelPosition;
		[branch] if (useAtlas)
		{
			ShadowAtlasTex.GetDimensions(width, height);
			tapUV = AtlasUV(uv, atlasRect, clampLo, clampHi);
			texelPosition = tapUV * float2(width, height) - 0.5;
			samples = ShadowAtlasTex.GatherRed(LinearSampler, (floor(texelPosition) + 1.0) / float2(width, height));
		}
		else
		{
			ShadowMaps.GetDimensions(width, height, slices);
			tapUV = TileUV(uv, tileScale, clampLo.x, clampHi.x);
			texelPosition = tapUV * float2(width, height) - 0.5;
			samples = ShadowMaps.GatherRed(LinearSampler, float3((floor(texelPosition) + 1.0) / float2(width, height), shadowIndex));
		}
		return BilinearCompare(samples, depth, frac(texelPosition));
	}

	// sampleCount: 1 = one bilinear tap at the center, anything else = the 8-tap rotated kernel.
	float GetSpotlightShadow(ShadowLightData shadowLightData, uint shadowIndex, float4 positionLS, float2x2 rotationMatrix, uint sampleCount)
	{
		const float tileScale = GetTileScale(shadowLightData);
		positionLS.xyz /= positionLS.w;
		positionLS.xy = positionLS.xy * 0.5 + 0.5;
		// Texel world size grows by 1/scale on reduced tiles; scale the
		// depth bias with it or small classes show acne.
		positionLS.z -= shadowLightData.ShadowLightParam.z / tileScale;

		const bool useAtlas = shadowLightData.AtlasRect.x > 0.0;
		float2 clampLo, clampHi;
		GetShadowTapClamp(useAtlas, shadowLightData.AtlasRect, tileScale, clampLo, clampHi);
		[branch] if (sampleCount <= 1) return SampleShadowTapBilinear(shadowIndex, positionLS.xy, positionLS.z, useAtlas, shadowLightData.AtlasRect, tileScale, clampLo, clampHi);
		float shadow = 0.0;

		// Dynamic loop instead of unrolling this branchy tap body 8x: measured
		// ~3x faster GPU cost AND ~29% faster fxc /O3 compile time versus the
		// unrolled version (Tracy zone comparison, 26k+ samples each side).
		[loop] for (int i = 0; i < 8; i++)
		{
			float2 sampleOffset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix);
			float2 uv = positionLS.xy + sampleOffset * PCFRadius2D;
			shadow += SampleShadowTap(shadowIndex, uv, positionLS.z, useAtlas, shadowLightData.AtlasRect, tileScale, clampLo, clampHi);
		}

		return shadow / 8.0;
	}

	/// Radius, in paraboloid units, of the rim a PCF tap is held inside: the tile guard, in texels of the
	/// tile's coarser axis, short of the edge the paraboloid pass rasterizes to.
	float GetParaboloidRimRadius(bool useAtlas, float4 atlasRect, float tileScale, bool isDualParaboloid)
	{
		float width, height, slices;
		[branch] if (useAtlas)
		{
			ShadowAtlasTex.GetDimensions(width, height);
			height *= atlasRect.y;
		}
		else
		{
			ShadowMaps.GetDimensions(width, height, slices);
			height *= tileScale;
		}
		return 1.0 - (isDualParaboloid ? 4.0 : 2.0) * TileGuardTexels / max(height, 1.0);
	}

	/// Pulls a tap back inside its own paraboloid: past the rim the map holds no depth and reads
	/// as lit, which lightens every shadow along the seam between the two halves.
	float2 ClampToParaboloid(float2 uv, bool lowerHalf, bool isDualParaboloid, float rimRadius)
	{
		float2 q;
		q.x = 2.0 * uv.x - 1.0;
		q.y = isDualParaboloid ? (lowerHalf ? 3.0 - 4.0 * uv.y : 4.0 * uv.y - 1.0) : 2.0 * uv.y - 1.0;
		const float q2 = dot(q, q);
		float2 clamped = uv;
		[branch] if (q2 > rimRadius * rimRadius)
		{
			q *= rimRadius * rsqrt(q2);
			clamped = float2(q.x * 0.5 + 0.5, isDualParaboloid ? (lowerHalf ? 3.0 - q.y : q.y + 1.0) * 0.25 : q.y * 0.5 + 0.5);
		}
		return clamped;
	}

	float SampleParaboloidShadowTaps(uint shadowIndex, float2 sampleUV, float depth, float2x2 rotationMatrix, bool isDualParaboloid, float tileScale, float4 atlasRect, float pcfRadius, float2 clampLo, float2 clampHi, bool lowerHalf, float rimRadius, bool useAtlas)
	{
		float shadow = 0.0;

		// See GetSpotlightShadow: dynamic loop instead of unrolling the
		// branchy tap body 8x.
		[loop] for (int i = 0; i < 8; i++)
		{
			float2 offset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix) * pcfRadius;
			float2 uv = ClampToParaboloid(sampleUV + offset, lowerHalf, isDualParaboloid, rimRadius);

			shadow += SampleShadowTap(shadowIndex, uv, depth, useAtlas, atlasRect, tileScale, clampLo, clampHi);
		}

		return shadow;
	}

	// PCF sample around a paraboloid UV.
	//   isDualParaboloid = true  : the slice contains two stacked paraboloids
	//                              (omni: upper in y∈[0,0.5], lower in y∈[0.5,1]).
	//   isDualParaboloid = false : the slice contains a single paraboloid filling
	//                              the whole y∈[0,1] (hemi).
	//   Every tap is held inside its own paraboloid's rim, so it never reads the
	//   other half or the empty corners of the slice.
	float SampleParaboloidShadow(uint shadowIndex, float2 sampleUV, float depth, float2x2 rotationMatrix, bool isDualParaboloid, float tileScale, float4 atlasRect, uint sampleCount, float pcfRadius)
	{
		const bool useAtlas = atlasRect.x > 0.0;
		float2 clampLo, clampHi;
		GetShadowTapClamp(useAtlas, atlasRect, tileScale, clampLo, clampHi);
		const bool lowerHalf = isDualParaboloid && sampleUV.y >= 0.5;
		const float rimRadius = GetParaboloidRimRadius(useAtlas, atlasRect, tileScale, isDualParaboloid);
		[branch] if (sampleCount <= 1) return SampleShadowTapBilinear(shadowIndex, ClampToParaboloid(sampleUV, lowerHalf, isDualParaboloid, rimRadius), depth, useAtlas, atlasRect, tileScale, clampLo, clampHi);
		float shadow;
		[branch] if (useAtlas)
			shadow = SampleParaboloidShadowTaps(shadowIndex, sampleUV, depth, rotationMatrix, isDualParaboloid, tileScale, atlasRect, pcfRadius, clampLo, clampHi, lowerHalf, rimRadius, true);
		else shadow = SampleParaboloidShadowTaps(shadowIndex, sampleUV, depth, rotationMatrix, isDualParaboloid, tileScale, atlasRect, pcfRadius, clampLo, clampHi, lowerHalf, rimRadius, false);
		return shadow / 8.0;
	}

	// In full-slice paraboloid UV like PCFRadius2D: TileUV / AtlasUV scale it into the tile, so it spans the same angle on every tile class.
	static const float SoftShadowSearchRadius = 0.012;
	static const float SoftShadowMaxRadius = 0.03;
	static const float ParaboloidUVPerRadian = 0.25;

	// PCF radius for a contact-hardened edge: wider the farther the receiver lies behind the blockers in front of it,
	// for a light whose source radius is sourceRadius of its range; the stock radius when the search finds no blocker.
	float GetParaboloidSoftRadius(uint shadowIndex, float2 sampleUV, float depth, float sourceRadius, float2x2 rotationMatrix, bool isDualParaboloid, float tileScale, float4 atlasRect)
	{
		const bool useAtlas = atlasRect.x > 0.0;
		float2 clampLo, clampHi;
		GetShadowTapClamp(useAtlas, atlasRect, tileScale, clampLo, clampHi);
		const bool lowerHalf = isDualParaboloid && sampleUV.y >= 0.5;
		const float rimRadius = GetParaboloidRimRadius(useAtlas, atlasRect, tileScale, isDualParaboloid);
		float4 depths = GatherShadowDepths(shadowIndex, ClampToParaboloid(sampleUV, lowerHalf, isDualParaboloid, rimRadius), useAtlas, atlasRect, tileScale, clampLo, clampHi);
		float4 blocks = float4(depths < depth);
		float blockerSum = dot(depths, blocks);
		float blockerCount = dot(blocks, 1.0);
		[loop] for (int i = 0; i < 8; i++)
		{
			float2 uv = ClampToParaboloid(sampleUV + mul(Random::SpiralSampleOffsets8[i], rotationMatrix) * SoftShadowSearchRadius, lowerHalf, isDualParaboloid, rimRadius);
			depths = GatherShadowDepths(shadowIndex, uv, useAtlas, atlasRect, tileScale, clampLo, clampHi);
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

	float GetOmnidirectionalShadow(ShadowLightData shadowLightData, uint shadowIndex, float4 positionLS, float2x2 rotationMatrix, uint sampleCount, float sourceRadius)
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
		const bool isOmni = (shadowLightData.ShadowLightParam.x == 2);

		bool lowerHalf = positionLS.z < 0;

		// Hemi only renders the +Z paraboloid; behind the light has no shadow data.
		// Returning 1.0 (fully lit) lets the light's own attenuation handle falloff
		// for points the engine never wrote shadow data for.
		if (!isOmni && lowerHalf)
			return 1.0;

		positionLS.xyz /= positionLS.w;

		float3 posOffset = lowerHalf ? float3(0, 0, -1) : float3(0, 0, 1);
		float3 lightDirection = normalize(normalize(positionLS.xyz) + posOffset);
		float2 sampleUV = lightDirection.xy / lightDirection.z * 0.5 + 0.5;

		// Y compression only applies to omni's dual layout. Hemi fills the whole
		// slice so its sampleUV.y stays in [0, 1] directly.
		if (isOmni)
			sampleUV.y = lowerHalf ? 1.0 - 0.5 * sampleUV.y : 0.5 * sampleUV.y;

		const float tileScale = GetTileScale(shadowLightData);
		float depth = saturate(length(positionLS.xyz) / shadowLightData.ShadowLightParam.y);
		// Bias scales with the tile's texel size, matching the spot path.
		depth -= shadowLightData.ShadowLightParam.z / tileScale;

		float pcfRadius = PCFRadius2D;
		[branch] if (sourceRadius > 0.0 && SharedData::lightLimitFixSettings.SoftShadowScale > 0.0 && sampleCount > 1)
			pcfRadius = GetParaboloidSoftRadius(shadowIndex, sampleUV, depth, sourceRadius / shadowLightData.ShadowLightParam.y, rotationMatrix, isOmni, tileScale, shadowLightData.AtlasRect);
		return SampleParaboloidShadow(shadowIndex, sampleUV, depth, rotationMatrix, isOmni, tileScale, shadowLightData.AtlasRect, sampleCount, pcfRadius);
	}

	/// A spotlight's falloff toward the edge of its cone at a position in its shadow projection: 1 on its axis, 0 at the edge and outside.
	float GetSpotlightFalloff(float4 positionLS)
	{
		positionLS.xy /= positionLS.w;
		return saturate(1.0 - dot(positionLS.xy, positionLS.xy));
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
		[branch] if (shadowLightData.ShadowLightParam.y <= 0)
		{
			result = shadowLightData.ShadowLightParam.y == 0 ? 1.0 : 0.0;
		}
		else
		{
			float4 positionLS = mul(shadowLightData.ShadowProj, float4(worldPositionWS, 1));

			[branch] if (shadowLightData.ShadowLightParam.x == 0)
			{
				float shadowBaseVisibility = GetSpotlightShadow(shadowLightData, shadowIndex, positionLS, rotationMatrix, sampleCount);
				float spotFalloff = GetSpotlightFalloff(positionLS);

				// Spotlight shadows define the light's footprint and must not fade toward fully lit.
				result = shadowBaseVisibility * spotFalloff;
			}
			else
			{
				float rawShadow = GetOmnidirectionalShadow(shadowLightData, shadowIndex, positionLS, rotationMatrix, sampleCount, sourceRadius);
				// Blend toward fully lit while the shadow fades in after this caster
				// first gained a shadow slot, so the shadow eases in instead of
				// popping on top of a light that was already visible.
				result = lerp(1.0, rawShadow, shadowLightData.FadeParam.x);
			}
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
		return positionLS.w > 0 ? GetSpotlightFalloff(positionLS) : 0.0;
	}
	float GetRasterLightShadow(Light light, float3 worldPositionWS, float2x2 rotationMatrix, uint samples, float sourceRadius, out bool coverage)
	{
		coverage = false;
		if (light.nativeSpot.w < 0.0f)
			return 1.0f;
		float result = GetShadowLightShadow(light.shadowMapIndex, worldPositionWS, rotationMatrix, samples, sourceRadius, coverage);
		if (light.nativeSpot.w > 0.0f && coverage) {
			float footprint = GetShadowLightFootprint(light.shadowMapIndex, worldPositionWS);
			return footprint > 1e-5f ? saturate(result / footprint) : 1.0f;
		}
		return result;
	}
