#ifndef ST_WIND
#define ST_WIND
#include "Common/SnowTransportLayout.hlsli"
#include "ScreenSpacePhysicalParticles/Fields/WindFieldSampling.hlsli"

// Local wind and shelter shared by particle motion and snow redistribution.
static const float STMinWakeSpeed = 12;
static const float STNearTap = 44, STMiddleTap = 96, STFarTap = 180, STCornerTap = 56;
static const float2 STNearWall = float2(30, 85), STMiddleWall = float2(58, 146), STFarWall = float2(96, 246);
static const float2 STSideWall = float2(34, 90), STCornerWall = float2(35, 100);
static const float STFreeAirOffset = 76, STFreeAirHeight = 168, STMaxLiftSpeed = 360;
static const float2 STEddyFrequency = float2(.029, .018), STCurlFrequency = float2(-.016, .026);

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
		float2 scale = float2(.5, -.5) / max(extent, .001);
		float2 uv = .5 + (p.xy - centre) * scale;
		float here;
		[branch] if (STHeight(field, uv, dims, here))
		{
			// Distinguish a separate overhead layer from differences in blanket height.
			float cover = saturate(smoothstep(32, 68, here - p.z) * tuning.x);
			[branch] if (cover > 0)
			{
				r.covered = true;
				r.flow *= 1 - .93 * cover;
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
				float lee = max(nearWall, max(.84 * smoothstep(STMiddleWall.x, STMiddleWall.y, mid), .56 * smoothstep(STFarWall.x, STFarWall.y, farUp)));
				float l = smoothstep(STSideWall.x, STSideWall.y, left), rr = smoothstep(STSideWall.x, STSideWall.y, right);
				float bl = smoothstep(STCornerWall.x, STCornerWall.y, backLeft), br = smoothstep(STCornerWall.x, STCornerWall.y, backRight);
				float clearPath = 1 - smoothstep(22, 72, ahead);
				float corner = (l - rr) * clearPath * (1 - nearWall) * (.42 + .58 * abs(bl - br));
				float flank = abs(bl - br);
				float wake = saturate(lee * (.16 + .84 * max(flank, 1 - nearWall)) + .48 * flank * (1 - abs(l - rr)));
				// A ridge falls away on opposing sides. One isolated edge or a constant slope is insufficient.
				float ridge = smoothstep(9, 36, max(min(-up, -ahead), min(-left, -right)) - (p.z - here)) *
				              (1 - lee) * clearPath * (1 - smoothstep(16, 65, p.z - here));
				float shelter = saturate(lee * tuning.x);
				float reduced = speed;
				[branch] if (shelter > .001)
				{
					// SSPP already resolves broad wind shadows. Cap against free air instead of
					// multiplying an already slow sample by a second full attenuation factor.
					float3 refAir = SSPPSampleWindField(p + float3(-axis * STFreeAirOffset, STFreeAirHeight));
					float refSpeed = all(isfinite(refAir)) ? length(refAir.xy) : 0;
					float reference = max(speed, refSpeed);
					reduced = min(speed, reference * (1 - .81 * shelter));
					r.supply = 1 - .82 * shelter;
				}
				float gain = clamp((.28 * ridge + .22 * abs(corner)) * tuning.y, 0, .45);
				float eddy = wake * tuning.z;
				float phase = dot(p.xy, STEddyFrequency) + .013 * p.z - tuning.w * 3.7;
				float curl = sin(phase) * cos(dot(p.xy, STCurlFrequency) + tuning.w * 1.9);
				float lateral = -.22 * corner * tuning.y + .46 * eddy * curl;
				float2 bent = axis * (1 + .08 * eddy * cos(phase)) + across * lateral;
				r.flow.xy = normalize(bent) * (reduced * (1 + gain));
				r.flow.z += min(reduced, STMaxLiftSpeed) * (.105 * ridge * tuning.y + .105 * eddy * cos(phase));
				r.supply += gain;
			}
		}
	}
	return r;
}
#endif
