
namespace ScreenSpaceShadows
{
	Texture2D<unorm float2> ScreenSpaceShadowsTexture : register(t45);

	// Half-resolution local-light contact shadows (LocalContactCS.hlsl): r = occlusion of the clustered lights
	// flagged LightFlags::ContactShadow, g = linear view depth; r is -1 where none reaches the surface. Apply it to
	// those lights only.
	// Nothing is bound while the pass is off, which GetDimensions reports as 0.
	Texture2D<float2> LocalContactShadowTexture : register(t68);

	/** @brief Weight of a local-contact texel at view depth sampleZ for a receiver at centerZ: 1 at equal depth, 0 past about 5%. */
	float LocalContactDepthWeight(float sampleZ, float centerZ)
	{
		return saturate(1.0 - abs(sampleZ - centerZ) / (0.05 * centerZ + 1.0));
	}

	/**
	 * @brief Clamps a texel to its eye's part of a dynamic-resolution grid that has one texel per texelPixels pixels.
	 * @param extent Used size of the grid; the right eye starts at the first texel past the seam.
	 */
	int2 ClampToEyeTexels(int2 texel, uint eyeIndex, uint texelPixels, int2 extent)
	{
		int2 texelMin = 0;
		int2 texelMax = extent - 1;
#if defined(VR)
		const uint eyeWidth = uint(SharedData::BufferDim.x * FrameBuffer::DynamicResolutionParams1.x + 0.5) >> 1;
		const int rightEyeStart = int((eyeWidth + texelPixels - 1u) / texelPixels);
		if (eyeIndex == 0)
			texelMax.x = rightEyeStart - 1;
		else
			texelMin.x = rightEyeStart;
#endif
		return clamp(texel, texelMin, texelMax);
	}

	/**
	 * @brief Depth-aware bilinear lookup in a half-resolution local-contact result, within one eye.
	 * @param position Packed render-resolution position, as SV_Position.
	 * @param extent Used size of contact.
	 * @return x = occlusion, y = its weight, 0 where no texel holds an estimate at that depth.
	 */
	float2 SampleLocalContact(Texture2D<float2> contact, float2 position, float viewZ, uint eyeIndex, int2 extent)
	{
		float2 p = position * 0.5 - 0.5;
		int2 base = int2(floor(p));
		float2 f = p - float2(base);
		float sum = 0.0;
		float weight = 0.0;
		[unroll] for (int i = 0; i < 4; i++)
		{
			int2 o = int2(i & 1, i >> 1);
			float2 t = contact.Load(int3(ClampToEyeTexels(base + o, eyeIndex, 2u, extent), 0));
			float w = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y) * LocalContactDepthWeight(t.y, viewZ) * (t.x >= 0.0);
			sum += t.x * w;
			weight += w;
		}
		return weight > 1e-3 ? float2(sum / weight, weight) : 0.0;
	}

	/** @brief Bound local contact texture size, or zero when the pass is unavailable. */
	uint2 GetLocalContactSize()
	{
		uint width, height;
		LocalContactShadowTexture.GetDimensions(width, height);
		return uint2(width, height);
	}

	/** @brief Sample the bound local contact texture within the active resolution. */
	float GetLocalContactShadow(float2 screenPosition, float viewZ, uint eyeIndex, uint2 size)
	{
		const int2 used = int2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy + 1.0) >> 1;
		return 1.0 - SampleLocalContact(LocalContactShadowTexture, screenPosition, viewZ, eyeIndex, min(used, int2(size))).x;
	}

	/** @brief Visibility for clustered local lights flagged ContactShadow; 1 while the pass is off. */
	float GetLocalContactShadow(float2 screenPosition, float viewZ, uint eyeIndex)
	{
		const uint2 size = GetLocalContactSize();
		float visibility = 1.0;
		[branch] if (size.x > 0)
			visibility = GetLocalContactShadow(screenPosition, viewZ, eyeIndex, size);
		return visibility;
	}

	/** @brief Self-shadowing for the lights GetLocalContactShadow covers, whose trace has no result on faces turned away from them. Blocks the light a normal map would still catch there; the fade hides the facets of smooth-shaded meshes. */
	float GetLocalContactFaceShadow(float3 faceNormal, float3 lightDirection)
	{
		return saturate(1.0 + 3.0 * dot(faceNormal, lightDirection));
	}

	float2 GetScreenSpaceShadows(float3 screenPosition, float2 uv, float noise)
	{
		return ScreenSpaceShadowsTexture.Load(int3(int2(screenPosition.xy), 0)).xy;
	}

	float GetScreenSpaceShadow(float3 screenPosition, float2 uv, float noise, uint eyeIndex)
	{
		return GetScreenSpaceShadows(screenPosition, uv, noise).x;
	}

	// Depth only represents the visible face. Back-side rays would shadow the receiver itself.
	float GetThinSurfaceScreenSpaceShadow(float3 screenPosition, float2 uv, float noise, float faceNdotL)
	{
		float weight = saturate(4.0 * faceNdotL);
		float shadow = 1.0;
		[branch] if (weight > 0.0)
			shadow = lerp(1.0, GetScreenSpaceShadows(screenPosition, uv, noise).x, weight);
		return shadow;
	}
}
