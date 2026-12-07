	// Per-eye stereo-stable IGN coord. In VR we use screenUV (per-eye via
	// CameraProj[eye]) instead of SV_Position so both eyes hash the same
	// value at the same world pixel — SV_Position differs between eyes in
	// a packed stereo buffer, producing per-eye jitter that reads as flicker
	// on contact-shadow recipients.
	//
	// BufferDim.x is the full packed stereo width (kMAIN spans both eyes
	// side-by-side), so the 0.5 factor lands us on the per-eye integer
	// pixel grid — same IGN frequency as flat mode for a buffer sized
	// (BufferDim.x/2, BufferDim.y). Do not drop the 0.5: that over-samples
	// IGN by ~2x in X, giving a higher-frequency noise pattern, not lower.
	float2 GetContactShadowNoiseCoord(float2 screenPosition, float2 screenUV)
	{
#if defined(VR)
		return screenUV * float2(SharedData::BufferDim.x * 0.5, SharedData::BufferDim.y);
#else
		return screenPosition;
#endif
	}

	// Skyrim's first-person viewmodel renders in a compressed depth range below this
	// linearized value; reject occluders there since the viewmodel isn't in the world.
	static const float CONTACT_SHADOW_FIRST_PERSON_MAX_DEPTH = 16.5;

	static const float CONTACT_SHADOW_REFERENCE_DEPTH = 100.0;

	static const uint CONTACT_SHADOW_COARSE_STEPS = 4;

	static const float CONTACT_SHADOW_MIN_PIXELS_PER_STEP = 1.0;

	static const float CONTACT_SHADOW_MIN_RAY_DEPTH = 1.0;

	static const float CONTACT_SHADOW_MARCH_EXPONENT = 2.0;

	static const float CONTACT_SHADOW_RAY_END_FADE = 4.0;

	static const float CONTACT_SHADOW_DEPTH_BIAS = 2.0 / 65536.0;

	static const float CONTACT_SHADOW_DISTANCE_FADE = 4.0;

	static const float CONTACT_SHADOW_INTENSITY_FADE = 10.0;

	/// Contact shadow strength at a view depth: full until the last quarter of Max Distance, then
	/// fading to none at it, so the shadow never switches off at one depth.
	float GetContactShadowDistanceFade(float viewDepth)
	{
		return saturate((1.0 - viewDepth / SharedData::lightLimitFixSettings.ContactShadowMaxDistance) * CONTACT_SHADOW_DISTANCE_FADE);
	}

	/// Contact shadow strength of a clustered light by its normalized falloff, easing in above Min
	/// Light Intensity, so a flickering radius never switches the shadow on and off.
	float GetContactShadowIntensityFade(float lightDistance, float invRadius)
	{
		const float falloff = saturate(lightDistance * invRadius);
		return saturate((1.0 - falloff * falloff - SharedData::lightLimitFixSettings.ContactShadowMinIntensity) * CONTACT_SHADOW_INTENSITY_FADE);
	}

	// Depth buffer raymarching for contact shadows, after Tomasz Stachowiak's (h3r2tic) gist
	// https://gist.github.com/h3r2tic/9c8356bdaefbe80b1a22ae0aaee192db (Apache-2.0 / MIT).
	struct ContactShadowRay
	{
		float2 uvOrigin;
		float2 uvDelta;
		float2 inverseDepth;
		float tMax;
	};

	// Ray bounds in per-eye mono UV, where [0,1] spans this eye's half of a packed stereo buffer.
	ContactShadowRay GetContactShadowRay(float3 viewPosition, float3 endPosition, uint a_eyeIndex)
	{
		ContactShadowRay ray;
		ray.uvOrigin = FrameBuffer::ViewToUV(viewPosition, true, a_eyeIndex);
		ray.uvDelta = FrameBuffer::ViewToUV(endPosition, true, a_eyeIndex) - ray.uvOrigin;
		ray.inverseDepth.x = rcp(viewPosition.z);
		ray.inverseDepth.y = rcp(endPosition.z) - ray.inverseDepth.x;

		const float2 room = saturate(ray.uvDelta >= 0.0 ? 1.0 - ray.uvOrigin : ray.uvOrigin);
		const float2 axisT = room / max(abs(ray.uvDelta), 1e-7);
		ray.tMax = min(1.0, min(axisT.x, axisT.y));
		return ray;
	}

	float GetContactShadowRayT(ContactShadowRay ray, float u)
	{
		return ray.tMax * pow(u, CONTACT_SHADOW_MARCH_EXPONENT);
	}

	float GetContactShadowRayDepth(ContactShadowRay ray, float t)
	{
		return rcp(ray.inverseDepth.x + ray.inverseDepth.y * t);
	}

	uint GetContactShadowPixelLimitedSteps(ContactShadowRay ray, uint requestedSteps)
	{
		// BufferDim.x spans both eyes in VR, so a per-eye UV delta covers only half that width:
		// without the 0.5 every step covers twice the intended screen distance.
#if defined(VR)
		const float2 pixelScale = float2(FrameBuffer::DynamicResolutionParams1.x * SharedData::BufferDim.x * 0.5,
			FrameBuffer::DynamicResolutionParams1.y * SharedData::BufferDim.y);
#else
		const float2 pixelScale = FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy;
#endif
		const float rayPixels = length(ray.uvDelta * ray.tMax * pixelScale);
		return min(requestedSteps, (uint)max(2.0, floor(rayPixels / CONTACT_SHADOW_MIN_PIXELS_PER_STEP)));
	}

	float2 GetContactShadowSceneDepths(float2 uv, uint a_eyeIndex)
	{
		const float2 coord = SharedData::ConvertUVToSampleUV(uv, a_eyeIndex);

		const float2 texel = coord * SharedData::BufferDim.xy - 0.5;
		const float2 maxBase = floor(FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy) - 2.0;
#if defined(VR)
		// Keep the 2x2 block inside this eye's half: a straddling block reads the other eye's
		// depth (phantom occluder at the seam). Widths are dynamic-resolution scaled.
		const float eyeWidth = FrameBuffer::DynamicResolutionParams1.x * SharedData::BufferDim.x * 0.5;
		const float minBaseX = a_eyeIndex ? ceil(eyeWidth) : 0.0;
		const float maxBaseX = floor(a_eyeIndex ? 2.0 * eyeWidth : eyeWidth) - 2.0;
#else
		const float minBaseX = 0.0;
		const float maxBaseX = maxBase.x;
#endif
		const float2 base = clamp(floor(texel), float2(minBaseX, 0.0), float2(maxBaseX, maxBase.y));
		const float2 weight = saturate(texel - base);

		const float4 depths = SharedData::DepthTexture.GatherRed(LinearSampler, (base + 1.0) * SharedData::BufferDim.zw);
		const float filtered = lerp(lerp(depths.w, depths.z, weight.x), lerp(depths.x, depths.y, weight.x), weight.y);
		const float nearest = weight.x < 0.5 ? (weight.y < 0.5 ? depths.w : depths.x) : (weight.y < 0.5 ? depths.z : depths.y);

		const float2 linearDepths = SharedData::GetScreenDepths(float4(filtered, nearest, 0, 0)).xy;
		return float2(max(linearDepths.x, linearDepths.y), min(linearDepths.x, linearDepths.y));
	}

	bool MayBeOccluded(ContactShadowRay ray, float thickness, uint a_eyeIndex)
	{
		float previousRayDepth = rcp(ray.inverseDepth.x);
		float previousDelta = 0.0;
		bool havePrevious = false;

		[unroll] for (uint i = 0; i < CONTACT_SHADOW_COARSE_STEPS; i++)
		{
			const float t = GetContactShadowRayT(ray, float(i + 1) / float(CONTACT_SHADOW_COARSE_STEPS));
			const float rayDepth = GetContactShadowRayDepth(ray, t);
			const float slack = abs(rayDepth - previousRayDepth);
			previousRayDepth = rayDepth;

			const float sceneDepth = SharedData::GetScreenDepth(ray.uvOrigin + ray.uvDelta * t, a_eyeIndex);
			if (sceneDepth <= CONTACT_SHADOW_FIRST_PERSON_MAX_DEPTH)
				return true;

			const float delta = rayDepth - sceneDepth;
			if (delta > -slack && delta < thickness + slack)
				return true;

			if (havePrevious && min(previousDelta, delta) < thickness && max(previousDelta, delta) > 0.0)
				return true;
			previousDelta = delta;
			havePrevious = true;
		}
		return false;
	}

	float ContactShadows(float3 viewPosition, float noise2D, float3 lightDirectionVS, float lightDistance, uint contactShadowSteps, uint a_eyeIndex = 0)
	{
		if (contactShadowSteps == 0)
			return 1.0;

		const float perspectiveScale = max(viewPosition.z, CONTACT_SHADOW_REFERENCE_DEPTH) / CONTACT_SHADOW_REFERENCE_DEPTH;
		const float thickness = SharedData::lightLimitFixSettings.ContactShadowDepthThickness * perspectiveScale;
		const float depthBias = CONTACT_SHADOW_DEPTH_BIAS * SharedData::CameraData.z / SharedData::CameraData.w;

		float rayLength = min(SharedData::lightLimitFixSettings.ContactShadowLength * perspectiveScale, lightDistance);
		rayLength = min(rayLength, (viewPosition.z - CONTACT_SHADOW_MIN_RAY_DEPTH) / max(-lightDirectionVS.z, 1e-6));

		const ContactShadowRay ray = GetContactShadowRay(viewPosition, viewPosition + lightDirectionVS * max(rayLength, 0.0), a_eyeIndex);
		const uint marchSteps = GetContactShadowPixelLimitedSteps(ray, contactShadowSteps);

		bool march = true;
		[branch] if (marchSteps > CONTACT_SHADOW_COARSE_STEPS)
			march = MayBeOccluded(ray, thickness, a_eyeIndex);

		float occlusion = 0.0;
		[branch] if (march)
		{
			const float jitter = 1.0 - noise2D;
			const float stepScale = rcp(float(marchSteps));
			[loop] for (uint i = 0; i < marchSteps; i++)
			{
				const float t = GetContactShadowRayT(ray, (float(i) + jitter) * stepScale);
				const float rayDepth = GetContactShadowRayDepth(ray, t);

				const float2 sceneDepths = GetContactShadowSceneDepths(ray.uvOrigin + ray.uvDelta * t, a_eyeIndex);

				const bool behindSurface = rayDepth > sceneDepths.x * (1.0 + sceneDepths.x * depthBias);

				const bool withinThickness = rayDepth - sceneDepths.y < thickness;

				if (sceneDepths.y > CONTACT_SHADOW_FIRST_PERSON_MAX_DEPTH && behindSurface && withinThickness) {
					occlusion = saturate((1.0 - t) * CONTACT_SHADOW_RAY_END_FADE);
					break;
				}
			}
		}

		return 1.0 - occlusion;
	}
