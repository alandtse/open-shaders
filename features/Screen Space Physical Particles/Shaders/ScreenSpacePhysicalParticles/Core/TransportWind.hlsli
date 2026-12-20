#ifndef ST_WIND
#define ST_WIND
#include "Common/Math.hlsli"
#include "Common/SnowTransportLayout.hlsli"
#include "ScreenSpacePhysicalParticles/Fields/WindFieldSampling.hlsli"

// Local wind and shelter shared by particle motion and snow redistribution.
static const float STMinWakeSpeed = 12;
static const float STMinShelter = .001;
static const float STNearTap = 44, STMiddleTap = 96, STFarTap = 180, STCornerTap = 56;
static const float2 STNearWall = float2(30, 85), STMiddleWall = float2(58, 146), STFarWall = float2(96, 246);
static const float2 STSideWall = float2(34, 90), STCornerWall = float2(35, 100);
static const float STFreeAirOffset = 76, STFreeAirHeight = 168, STMaxLiftSpeed = 360;
static const float2 STEddyFrequency = float2(.029, .018), STCurlFrequency = float2(-.016, .026);
static const float2 STCoverRange = float2(32, 68), STClearPathRange = float2(22, 72);
static const float2 STRidgeReliefRange = float2(9, 36), STRidgeClearanceRange = float2(16, 65);
static const float STCoverWindCut = .93;
static const float STMiddleLeeWeight = .84, STFarLeeWeight = .56;
static const float STCornerBase = .42, STCornerAsymmetry = .58;
static const float STWakeFloor = .16, STWakeFlankWeight = .84, STFlankWakeWeight = .48;
static const float STShelterWindCut = .81, STShelterSupplyCut = .82;
static const float STRidgeGain = .28, STCornerGain = .22, STMaxGain = .45;
static const float STEddyVerticalRate = .013, STEddyTimeScale = 3.7, STCurlTimeScale = 1.9;
static const float STCornerLateral = -.22, STEddyLateral = .46, STEddyBend = .08;
static const float STRidgeLift = .105, STEddyLift = .105;

struct STAir
{
	float3 flow;
	float supply;
	bool covered;
};
bool STHeight(Texture2D<float> field, float2 uv, uint2 dims, out float h)
{
	h = 0;
	if (any(uv < 0) || any(uv >= 1))
		return false;
	h = field.Load(int3(int2(uv * dims), 0));
	return isfinite(h) && h > STHeightFloor;
}
// A missing tap must not resemble a cliff, a wall or a cavity.
float STDelta(Texture2D<float> field, float2 uv, uint2 dims, float z)
{
	float h;
	bool valid = STHeight(field, uv, dims, h);
	return valid ? h - z : 0;
}
STAir STWind(Texture2D<float> field, float2 centre, float extent, float3 p, float3 air, float4 tuning)
{
	STAir r = (STAir)0;
	r.flow = all(isfinite(air)) ? air : float3(0, 0, 0);
	float speed = length(r.flow.xy);
	r.supply = 1;
	r.covered = false;
	uint2 dims;
	field.GetDimensions(dims.x, dims.y);
	[branch] if (any(tuning.xyz > 0) && extent > 0 && all(isfinite(p)) && all(dims > 0))
	{
		float2 scale = float2(.5, -.5) / max(extent, EPSILON_DIVISION_COARSEST);
		float2 uv = .5 + (p.xy - centre) * scale;
		float here;
		[branch] if (STHeight(field, uv, dims, here))
		{
			// Distinguish a separate overhead layer from differences in blanket height.
			float cover = saturate(smoothstep(STCoverRange.x, STCoverRange.y, here - p.z) * tuning.x);
			[branch] if (cover > 0)
			{
				r.covered = true;
				r.flow *= 1 - STCoverWindCut * cover;
				r.supply = 1 - cover;
			}
			else if (speed >= STMinWakeSpeed)
			{
				float2 axis = r.flow.xy / speed, across = float2(-axis.y, axis.x);
				float2 d = axis * scale, s = across * scale;
				float up = STDelta(field, uv - d * STNearTap, dims, p.z);
				float mid = STDelta(field, uv - d * STMiddleTap, dims, p.z);
				float farUp = STDelta(field, uv - d * STFarTap, dims, p.z);
				float left = STDelta(field, uv + s * STNearTap, dims, p.z);
				float right = STDelta(field, uv - s * STNearTap, dims, p.z);
				float ahead = STDelta(field, uv + d * STNearTap, dims, p.z);
				float backLeft = STDelta(field, uv - d * STCornerTap + s * STNearTap, dims, p.z);
				float backRight = STDelta(field, uv - d * STCornerTap - s * STNearTap, dims, p.z);
				// Taller, nearer silhouettes block more wind. Ignore ordinary inclined slopes.
				float nearWall = smoothstep(STNearWall.x, STNearWall.y, up);
				float lee = max(nearWall, max(STMiddleLeeWeight * smoothstep(STMiddleWall.x, STMiddleWall.y, mid), STFarLeeWeight * smoothstep(STFarWall.x, STFarWall.y, farUp)));
				float l = smoothstep(STSideWall.x, STSideWall.y, left), rr = smoothstep(STSideWall.x, STSideWall.y, right);
				float bl = smoothstep(STCornerWall.x, STCornerWall.y, backLeft), br = smoothstep(STCornerWall.x, STCornerWall.y, backRight);
				float clearPath = 1 - smoothstep(STClearPathRange.x, STClearPathRange.y, ahead);
				float corner = (l - rr) * clearPath * (1 - nearWall) * (STCornerBase + STCornerAsymmetry * abs(bl - br));
				float flank = abs(bl - br);
				float wake = saturate(lee * (STWakeFloor + STWakeFlankWeight * max(flank, 1 - nearWall)) + STFlankWakeWeight * flank * (1 - abs(l - rr)));
				// A ridge falls away on opposing sides. One isolated edge or a constant slope is insufficient.
				float ridge = smoothstep(STRidgeReliefRange.x, STRidgeReliefRange.y, max(min(-up, -ahead), min(-left, -right)) - (p.z - here)) *
				              (1 - lee) * clearPath * (1 - smoothstep(STRidgeClearanceRange.x, STRidgeClearanceRange.y, p.z - here));
				float shelter = saturate(lee * tuning.x);
				float reduced = speed;
				[branch] if (shelter > STMinShelter)
				{
					// SSPP already resolves broad wind shadows. Cap against free air instead of
					// multiplying an already slow sample by a second full attenuation factor.
					float3 refAir = SSPPSampleWindField(p + float3(-axis * STFreeAirOffset, STFreeAirHeight));
					float refSpeed = all(isfinite(refAir)) ? length(refAir.xy) : 0;
					float reference = max(speed, refSpeed);
					reduced = min(speed, reference * (1 - STShelterWindCut * shelter));
					r.supply = 1 - STShelterSupplyCut * shelter;
				}
				float gain = clamp((STRidgeGain * ridge + STCornerGain * abs(corner)) * tuning.y, 0, STMaxGain);
				float eddy = wake * tuning.z;
				float phase = dot(p.xy, STEddyFrequency) + STEddyVerticalRate * p.z - tuning.w * STEddyTimeScale;
				float curl = sin(phase) * cos(dot(p.xy, STCurlFrequency) + tuning.w * STCurlTimeScale);
				float lateral = STCornerLateral * corner * tuning.y + STEddyLateral * eddy * curl;
				float2 bent = axis * (1 + STEddyBend * eddy * cos(phase)) + across * lateral;
				r.flow.xy = normalize(bent) * (reduced * (1 + gain));
				r.flow.z += min(reduced, STMaxLiftSpeed) * (STRidgeLift * ridge * tuning.y + STEddyLift * eddy * cos(phase));
				r.supply += gain;
			}
		}
	}
	return r;
}
#endif
