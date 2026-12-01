#pragma once
#include "Features/NRD/RenderContext.h"

struct NRD;

namespace NRDStereo
{
	/** @brief Render-thread scope for sequential eye-local NRD and consumer passes. */
	class EyeScope
	{
	public:
		EyeScope(NRD& primary, uint32_t eyeIndex);
		~EyeScope();
		EyeScope(const EyeScope&) = delete;
		EyeScope& operator=(const EyeScope&) = delete;
	};

	/** @brief Eye selected by the active scope (zero outside a scope). */
	uint32_t Eye();
	/** @brief Active eye's service, or null if unavailable or outside a scope. */
	NRD* CurrentService();
	NRD* RightNRD();
	const NRD* RightNRDDebug();
	/** @brief Invalidate right-eye history and cached crop resources on next use. */
	void InvalidateStereo();
	/** @brief Crop a packed input to the selected eye; borrowed until the next crop of this slot. */
	ID3D11ShaderResourceView* Crop(NRDRendering::Input slot, ID3D11ShaderResourceView* source);
}
