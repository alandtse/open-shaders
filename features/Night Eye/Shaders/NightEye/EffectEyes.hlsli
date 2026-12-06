// SPDX-License-Identifier: GPL-3.0-or-later
// Ported from Truly Night Eye 1.0 by Aswordmaster.
#if !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
	[branch] if (NightEye::HasEyeshine())
	{
		float nightEyeShape = saturate(Color::RGBToLuminance(baseTexColor.xyz)) * saturate(alpha);
#	if !defined(MOTIONVECTORS_NORMALS)
		// Fog factors in Open Shaders' current Effect shader are scoped inside
		// its medium-composite branch. Use the input fog attenuation instead;
		// the advanced exponential-height-fog term is not duplicated here.
		if (!composeMedium)
			nightEyeShape *= 1.0 - saturate(Color::FogAlpha(input.FogParam.w));
#	endif
		blendedColor += NightEye::GetEyeshine() * nightEyeShape;
	}
#endif
