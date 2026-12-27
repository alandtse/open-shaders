#ifndef SSGI_POSITION_RECONSTRUCTION
#define SSGI_POSITION_RECONSTRUCTION

namespace SSGIPosition
{
	/**
	 * @brief Undoes the VR doubling of the NDC-to-view x scale.
	 *
	 * The CPU doubles the x scale for VR so per-pixel sizes are right on the side-by-side target.
	 * Positions rebuilt from eye-local screen coordinates need the original scale.
	 *
	 * @param ndcToViewMul Per-eye NDC-to-view scale as uploaded in the SSGI constant buffer.
	 * @param sideBySideScaled True when the x scale carries the VR side-by-side doubling.
	 */
	float2 EyeLocalNDCToViewMul(const float2 ndcToViewMul, const bool sideBySideScaled)
	{
		return sideBySideScaled ? float2(ndcToViewMul.x * 0.5, ndcToViewMul.y) : ndcToViewMul;
	}

	/**
	 * @brief Rebuilds a view-space position from an eye-local screen position and view-space depth.
	 *
	 * @param screenPos Eye-local screen position in [0, 1].
	 * @param viewspaceDepth View-space depth.
	 * @param ndcToViewMul Per-eye NDC-to-view scale as uploaded in the SSGI constant buffer.
	 * @param ndcToViewAdd Per-eye NDC-to-view offset as uploaded in the SSGI constant buffer.
	 * @param sideBySideScaled True when the x scale carries the VR side-by-side doubling.
	 */
	float3 ScreenToViewEyeLocal(const float2 screenPos, const float viewspaceDepth, const float2 ndcToViewMul, const float2 ndcToViewAdd, const bool sideBySideScaled)
	{
		const float2 mul = EyeLocalNDCToViewMul(ndcToViewMul, sideBySideScaled);
		return float3((mul * screenPos + ndcToViewAdd) * viewspaceDepth, viewspaceDepth);
	}
}

#endif
