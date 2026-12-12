#pragma once

#include "VRAPI/CSinterface001.h"
#include "VRAPI/OSWindTypes.h"

namespace CSPluginAPI::detail
{
	/** @brief Open Shaders' CSAP object: the shared revision-1 to revision-4 slots, then provider-only slots. */
	struct LegacyWindInterface : ICSInterface001
	{
		/** @brief Slot 23, called by consumers built against Open Shaders 2.26.0; not part of the shared CSAP contract. */
		virtual bool SampleWindExcludingHavokImpulses(const WindVector* positions, WindSampleWithHavokExclusion* samples, uint32_t count) = 0;
	};
}
