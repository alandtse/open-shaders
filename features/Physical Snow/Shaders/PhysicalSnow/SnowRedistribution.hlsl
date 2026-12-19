#include "ScreenSpacePhysicalParticles/Core/TransportWind.hlsli"
#include "SnowDeformation/MaterialCoverage.hlsli"
#include "SnowDeformation/TransportState.hlsli"

cbuffer RedistributionParams : register(b0)
{
	int2 Minimum;
	float Depth, Dt;
	float2 Center;
	float Extent, Pockets;
	float2 WaterCenter;
	float WaterExtent, WaterReady;
	float2 MaterialBase;
	float2 PlayerXY;
	float4 Wind;
	float BankLimit, ErosionFraction, CaptureStrength, Repose;
	float Settling, Diagonal, Taper, Spread;
	float Feed, Supply, Retain, ErosionGuard;
	float OpenReserve, ObstacleHold, PocketMode, Tails;
};
static const float Persistence = saturate(PocketMode);
static const uint cardinalMask = 15u;
static const uint resetEventCount = 65536u;
static const float minCoverage = .05, transportCoverage = .6;
static const float rangeMargin = 200, maxRange = 1500, freeAirHeight = 192;
static const float overheadClearance = 28, groundTolerance = 10;
static const float2 windRange = float2(35, 225);
static const float shoulderSpan = 3.6, lipClearance = 22;
static const uint activeNode = 0, outsideRange = 1, missingHeight = 2, unknownMaterial = 3;
static const uint thinCover = 4, capped = 5, wet = 6, overhead = 7, uneven = 8;
static const float diagonalScale = 1.41421356;
static const float backedLipHeight = 15.12, minRelief = .01;
static const float minFlow = .001;
static const float2 shelterRange = float2(.05, .22);
static const float steepFraction = .80, maxLeeTransfer = .10, leeSettleRate = .36;

float availableRelief() { return min(BankLimit, STMaxDepth - Depth); }
float openness(SnowNode n) { return 1 - smoothstep(.025, .32, max(abs(n.edge), n.retention)); }
float pocketSupport(SnowNode n, float strength)
{
	return strength * smoothstep(.30, .64, n.retention) * smoothstep(1, 7, n.delta);
}

struct Exchange
{
	SnowNode node;
	float2 flux;
	float room, land;
	float2 downwind;  // Ambient wind above the wake, scaled by gust strength.
};
#if defined(PREPARE_SNOW)
Texture2D<float> Roof : register(t0);
Texture2D<float> Terrain : register(t1);
Texture2D<float> SolidField : register(t2);
Texture2D<float> Geometry : register(t10);
Texture2D<float4> LandGrid : register(t11);
Texture2D<float> Water : register(t3);
Texture2D<float4> Blanket : register(t4);
StructuredBuffer<SnowNode> Previous : register(t5);
StructuredBuffer<uint> Events : register(t6);
SamplerState MaterialSampler : register(s0);
RWStructuredBuffer<Exchange> Offers : register(u0);

// Sample height above nearby terrain, so a steady hillside does not act as a wall.
// The short taps also catch posts between the 32-unit transport samples.
float obstruction(float2 uv, uint2 roofDim, uint2 terrainDim, float z)
{
	float top, base;
	if (!STHeight(Roof, uv, roofDim, top))
		return 0;
	if (!STHeight(Terrain, uv, terrainDim, base))
		return 0;
	return smoothstep(14, 68, top - max(base + Depth, z));
}
float proximity(float2 uv, float2 stepUV, uint2 rd, uint2 td, float z)
{
	float nearTap = max(obstruction(uv + stepUV * .5, rd, td, z), obstruction(uv + stepUV, rd, td, z));
	float midTap = max(obstruction(uv + stepUV * 1.5, rd, td, z), obstruction(uv + stepUV * 2, rd, td, z));
	float farTap = max(obstruction(uv + stepUV * 3, rd, td, z), obstruction(uv + stepUV * 4, rd, td, z));
	return max(nearTap, max(.64 * midTap, .25 * farTap));
}
// Check half-cell crossings against scene heights as well as both endpoints.
// Only the west/south endpoint owns a +X/+Y crossing to avoid rounding differences.
bool crossing(float2 xy, uint2 td, uint2 rd, uint2 sd)
{
	float2 uv = .5 + (xy - Center) * float2(.5, -.5) / Extent;
	float ground = 0, top = 0, solid = 0;
	if (!STHeight(Terrain, uv, td, ground) || !STHeight(Roof, uv, rd, top) || !STHeight(Geometry, uv, sd, solid))
		return false;
	if (top > ground + Depth + overheadClearance || abs(solid - ground) > Depth + groundTolerance)
		return false;
	if (WaterReady > 0) {
		uint2 wd;
		Water.GetDimensions(wd.x, wd.y);
		float h = 0;
		if (STHeight(Water, .5 + (xy - WaterCenter) * float2(.5, -.5) / WaterExtent, wd, h) && h >= ground - .5)
			return false;
	}
	return true;
}
// Erosion can hide a clearance cap in the rendered blanket. Check the
// original LAND samples and the same 32-unit confirmations as capLift.
bool hasClearance(int2 slot)
{
	int2 halfCell = slot & 1;
	[unroll] for (int y = 0; y <= 1; y++)
	{
		[unroll] for (int x = 0; x <= 1; x++)
		{
			int2 corner = int2(x, y);
			int2 d = halfCell - 2 * corner;
			if (all(abs(d) < 2)) {
				float4 grid = LandGrid.Load(int3(((slot >> 1) + corner) & 127, 0));
				uint bit = 1u << ((d.y + 1) * 3 + d.x + 1);
				if (grid.y < 0 || (grid.z < 1 && !((uint)grid.w & 0x1efu & bit)))
					return false;
			}
		}
	}
	return true;
}
void prepare(int2 slot, out Exchange e)
{
	e = (Exchange)0;
	int2 cell = 2 * Minimum + ((slot - 2 * Minimum) & (STGridWidth - 1));
	uint i = SnowSlot(cell);
	SnowNode prev = Previous[i];
	bool same = all(prev.cell == cell) && isfinite(prev.delta);
	e.node.cell = cell;
	e.node.delta = same ? prev.delta : 0;
	e.node.surfaceZ = STInvalidHeight;
	e.node.activity = uint2(Events[2 * i], Events[2 * i + 1]);
	float2 xy = float2(cell) * STCellSize;
	float2 uv = .5 + (xy - Center) * float2(.5, -.5) / Extent;
	e.node.ground = STInvalidHeight;
	e.node.reason = outsideRange;
	float range = min(Extent - rangeMargin, maxRange);
	float distanceXY = length(xy - PlayerXY);
	if (distanceXY >= range)
		return;
	uint2 dim, terrainDim, solidDim;
	Terrain.GetDimensions(terrainDim.x, terrainDim.y);
	SolidField.GetDimensions(solidDim.x, solidDim.y);
	Roof.GetDimensions(dim.x, dim.y);
	float land = 0, solid = 0, roof = 0;
	e.node.reason = missingHeight;
	if (!STHeight(Terrain, uv, terrainDim, land))
		return;
	e.node.ground = land;
	if (!STHeight(SolidField, uv, solidDim, solid) || !STHeight(Roof, uv, dim, roof))
		return;
	e.node.reason = unknownMaterial;
	float4 b = Blanket.Load(int3(slot * 2, 0));
	if (b.w < STFullCoverage || !all(isfinite(b)))
		return;
	SDMaterial mat = SDMaterialAt(xy - MaterialBase, 1, MaterialSampler);
	float coverage = saturate(max(b.z, mat.first.x));
	if (mat.valid < .5)
		return;
	e.node.reason = thinCover;
	if (coverage < minCoverage) {
		e.node.delta = 0;
		return;
	}
	if (coverage < transportCoverage)
		return;
	e.node.reason = capped;
	if (b.y < STFullCoverage * b.x || (b.x < Depth && !hasClearance(slot)))
		return;
	float snow = SDInitialBlanketHeight(coverage, Depth * coverage, float2(slot) * .5);
	e.node.reason = thinCover;
	if (snow < 1)
		return;
	e.node.reason = wet;
	if (WaterReady > 0) {
		uint2 wd;
		Water.GetDimensions(wd.x, wd.y);
		float water = 0;
		float2 wuv = .5 + (xy - WaterCenter) * float2(.5, -.5) / WaterExtent;
		if (STHeight(Water, wuv, wd, water) && water >= land - .5)
			return;
	}
	// A bank must not make a neighbouring roof eligible as it grows.
	float geometry = 0;
	if (!STHeight(Geometry, uv, solidDim, geometry)) {
		e.node.reason = missingHeight;
		return;
	}
	// Only the lower, bare collision layer can confirm a wall. A roof overhead
	// with open space underneath does not support a vertical face of snow.
	e.node.limit = geometry - land > Depth + overheadClearance ? -1 : 0;
	e.node.reason = overhead;
	if (roof > land + Depth + overheadClearance)
		return;
	e.node.reason = uneven;
	if (abs(geometry - land) > Depth + groundTolerance)
		return;
	e.node.reason = activeNode;
	// Only the same live cell can inherit temporary shelter.
	if (ObstacleHold > 0 && same && prev.reason == activeNode && isfinite(prev.shelter))
		e.node.shelter = saturate(prev.shelter);
	// Propagate demand only from live, same-world ground. No snow or flux
	// is carried between ticks by this signal. Revalidate each link below.
	if (same && prev.reason == activeNode && isfinite(prev.supplyPath))
		e.node.supplyPath = saturate(prev.supplyPath);
	e.node.links = (crossing(xy + float2(16, 0), terrainDim, dim, solidDim) ? 1u : 0u) | (crossing(xy + float2(0, 16), terrainDim, dim, solidDim) ? 2u : 0u) | (crossing(xy + float2(16, 16), terrainDim, dim, solidDim) ? 4u : 0u);
	float z = max(solid, land + snow * (b.x / Depth));
	e.node.surfaceZ = z;
	e.land = land;
	e.room = max(0, availableRelief() - e.node.delta);
	float3 p = float3(xy, z);
	float3 raw = SSPPSampleWindField(p + float3(0, 0, STWindSampleHeight));
	STAir air = STWind(Roof, Center, Extent, p, raw, Wind);
	// Wind above the surface supplies a consistent direction in a slow recirculating wake.
	float2 ref = SSPPSampleWindField(p + float3(0, 0, freeAirHeight)).xy;
	float speed = length(air.flow.xy);
	if (!isfinite(speed) || air.covered) {
		e.node.reason = overhead;
		e.node.surfaceZ = STInvalidHeight;
		return;
	}
	if (!all(isfinite(ref)) || length(ref) < 35)
		ref = air.flow.xy;
	float forcing = length(ref);
	e.node.speed = speed;
	if (forcing <= 35 && speed <= 35)
		return;
	float2 dir = ref / max(forcing, minFlow);
	float2 windDir = speed > 35 ? air.flow.xy / speed : dir;
	float2 offset = dir * float2(16, -16) / Extent;
	float front = proximity(uv, offset, dim, terrainDim, z);
	float behind = proximity(uv, -offset, dim, terrainDim, z);
	e.node.edge = front >= behind ? front : -behind;
	e.node.retention = saturate(max(front, behind) * CaptureStrength);

	uint2 diff = e.node.activity - prev.activity;
	float2 activity = same && all(diff < resetEventCount) ? saturate(float2(diff) * .25) : 0;
	float response = (1 + .45 * activity.x) * (1 - .45 * activity.y);
	float fade = 1 - smoothstep(range * .58, range, distanceXY);
	float loose = saturate((solid - land + 3) / max(snow, 1));
	float mobile = Dt * 1.35 * response * fade * lerp(.48, 1, loose) * smoothstep(1, 6, snow);
	// Feed a bank from adjacent exposed snow. At its crest the flow stalls.
	// On the downwind side return flow entrains snow from the outer wake.
	float drive = smoothstep(windRange.x, windRange.y, speed) * min(air.supply, 1.25);
	float gust = smoothstep(windRange.x, windRange.y, forcing);
	e.downwind = dir * gust;
	float2 forward = windDir * drive;
	if (front > behind)
		forward = lerp(forward, dir * max(drive, .88 * gust), saturate(front * CaptureStrength));
	float wake = saturate(behind * 4 * CaptureStrength);
	float2 drift = lerp(forward, -dir * .74 * gust, wake);
	float stall = lerp(1, .055, smoothstep(.34, 1, e.node.retention));
	float available = max(0, e.node.delta + ErosionFraction * Depth);
	e.flux = drift * (stall * mobile * saturate(available / max(.12 * Depth, .01)));
	return;
}
[numthreads(8, 8, 1)] void PrepareSnow(uint3 id : SV_DispatchThreadID) {
	Exchange offer;
	prepare(int2(id.xy), offer);
	Offers[SnowSlot(id.xy)] = offer;
}

#else
StructuredBuffer<Exchange> Field : register(t0);
static const int2 offsets[8] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
	int2(1, 1), int2(-1, -1), int2(-1, 1), int2(1, -1) };
#	if defined(PROFILE_SNOW)
RWStructuredBuffer<Exchange> Shaped : register(u0);
// During preparation links holds the three positive crossing tests. The completed
// field instead stores an eight-bit mask, shared with surface reconstruction.
Exchange atCell(int2 c) { return Field[SnowSlot(c)]; }
bool viable(Exchange a, int2 c)
{
	return all(a.node.cell == c) && a.node.surfaceZ > STHeightFloor;
}
bool straight(Exchange a, Exchange b, int2 d)
{
	uint test = d.x != 0 ? 1u : 2u;
	uint mask = d.x + d.y > 0 ? a.node.links : b.node.links;
	return (mask & test) != 0 && viable(b, a.node.cell + d) && abs(a.land - b.land) < 22;
}
bool connected(Exchange a, Exchange b, int2 d)
{
	if (d.x * d.y == 0)
		return straight(a, b, d);
	int2 x = int2(d.x, 0), y = int2(0, d.y);
	Exchange u = atCell(a.node.cell + x), v = atCell(a.node.cell + y);
	// Require both routes around the corner, plus clearance at its centre.
	int2 origin = a.node.cell + min(d, int2(0, 0));
	uint mid = Field[SnowSlot(origin)].node.links;
	return (mid & 4u) != 0 && abs(a.land - b.land) < 22 &&
	       straight(a, u, x) && straight(a, v, y) && straight(u, b, y) && straight(v, b, x);
}
// Only physical edges constrain a bank. Treating the capture boundary as a lip causes a moving seam.
float shelterStrength(Exchange a)
{
	return a.node.edge < -.05 ? smoothstep(.18, .64, a.node.retention) *
	                                (1 - .65 * smoothstep(65, 245, a.node.speed)) :
	                            0;
}
// Evaluate both limits in the same walk. Use the response at the boundary
// for the full shoulder, including on the second and third rows inland.
float2 shoulder(Exchange start, int2 d, bool diagonal)
{
	Exchange prev = start;
	[loop] for (int i = 1; i <= 4; i++)
	{
		int2 q = start.node.cell + d * i;
		Exchange b = atCell(q);
		if (any(b.node.cell != q))
			break;
		if (!connected(prev, b, d)) {
			uint reason = b.node.reason;
			bool backed = b.node.limit < 0;
			if ((reason > activeNode && reason < thinCover) || (backed && reason != overhead))
				break;
			// A missing diagonal alone can be a blocked side route into a valid
			// cell. Both cardinal rays already account for that corner.
			if (diagonal && reason == activeNode)
				break;
			float distance = i * (diagonal ? diagonalScale : 1);
			float base = smoothstep(0, shoulderSpan * Spread, distance);
			float support = 0;
			// A roof can hide a vertical drop even when collision reports backing.
			if (backed)
				support = saturate(backedLipHeight / max(minRelief, availableRelief()));
			else if (reason == activeNode && abs(prev.land - b.land) < lipClearance)
				support = .18 * shelterStrength(prev);
			else if (reason == thinCover || reason == capped || reason == overhead || reason == uneven) {
				float obstacle = smoothstep(.19, .64, prev.node.retention);
				support = .31 * obstacle + .09 * shelterStrength(prev);
			}
			return float2(backed ? 1 : base, lerp(base, 1, support));
		}
		prev = b;
		if (i * (diagonal ? diagonalScale : 1) >= shoulderSpan * Spread)
			break;
	}
	return 1;
}
[numthreads(8, 8, 1)] void ProfileSnow(uint3 id : SV_DispatchThreadID) {
	uint k = SnowSlot(id.xy);
	Exchange a = Field[k];
	uint mask = 0;
	float2 shape = 1;
	float2 leePull = 0;
	float relay = 0, upstream = 0;
	[branch] if (a.node.surfaceZ > STHeightFloor)
	{
		[loop] for (int j = 0; j < 8; j++)
		{
			int2 d = offsets[j];
			Exchange other = atCell(a.node.cell + d);
			if (connected(a, other, d)) {
				mask |= 1u << j;
				// Only deflect existing transport into connected pockets with room.
				// Opposing pockets cancel, and a calm source cannot generate flux.
				if (j < 4 && Pockets > 0) {
					float lee = shelterStrength(other) * saturate(other.room / 6);
					if (dot(a.flux, float2(d)) >= 0)
						leePull += float2(d) * lee;
					// A short approach to a pocket may also draw a little from its
					// neighbours. Each step still crosses only one verified link.
					relay = max(relay, lee);
					upstream = max(upstream, other.node.supplyPath);
				}
			}
			if (Taper > 0)
				shape = min(shape, shoulder(a, d, j >= 4));
		}
		float full = availableRelief();
		float original = full * lerp(1, shape.x, Taper);
		a.node.limit = lerp(original, full * lerp(1, shape.y, Taper), Pockets);
		a.node.limitChange = a.node.limit - original;
		// Isolated shelter readings must decay unless the narrow bank still has support.
		uint routes = countbits(mask & cardinalMask);
		float narrow = routes == 1 ? 1 : routes == 2 ? .55 :
		                                               0;
		float anchor = pocketSupport(a.node, Persistence * ObstacleHold * Pockets * narrow);
		// Normal memory lasts eight simulated seconds, up to 24 in recesses.
		// Forget it on loss of backing, wind reversal or disconnection.
		float measured = Pockets * shelterStrength(a);
		float memory = min(Pockets, max(0, a.node.shelter - Dt / (8 + 16 * anchor)));
		float support = mask != 0 && a.node.edge < -.05 ? smoothstep(.05, .24, a.node.retention) : 0;
		a.node.shelter = lerp(measured, max(measured, memory), ObstacleHold * support);
		// A deep recess still shields its base under sustained wind.
		// The geometric contribution disappears when the obstacle is lost.
		float refuge = anchor * support;
		a.node.shelter = max(a.node.shelter, .78 * refuge);
		float pull = length(leePull);
		if (pull > minFlow) {
			float share = .24 * Pockets * saturate(pull);
			a.flux = lerp(a.flux, leePull * (length(a.flux) / pull), share);
		}
		a.flux *= 1 - .55 * a.node.shelter;
		a.flux *= 1 - .45 * Retain * refuge;
		uint cardinal = mask & cardinalMask;
		uint degree = routes;
		bool corner = degree == 2 && cardinal != 3u && cardinal != 12u;
		float exposure = max(a.node.shelter, .36 * Pockets * smoothstep(.25, .85, a.node.retention));
		float capture = degree == 1 ? exposure : corner  ? .74 * exposure :
		                                     degree == 2 ? .46 * a.node.shelter :
		                                                   0;
		// Limit the relay to narrow approaches. The decreasing weight points
		// into the recess, so equally sheltered neighbours cannot pump in circles.
		float approach = degree >= 2 && degree <= 3 ? .28 * Pockets * relay : 0;
		// Reduce wind export on a supported narrow crest and its approach.
		float hold = ObstacleHold * Pockets * support;
		float recess = degree <= 2 ? smoothstep(.20, .76, a.node.retention) : 0;
		float shoulderHold = hold * max(recess, .45 * saturate(upstream + .3 * relay));
		a.flux *= 1 - .76 * Retain * shoulderHold * smoothstep(-4, 5, a.node.delta);
		capture = max(capture, hold * recess);
		a.node.drawWeight = Feed * max(capture, approach);
		// Path demand decays at each hop so a closed pocket cannot keep pulling snow across the map.
		float need = saturate((a.node.limit - a.node.delta) / 4);
		float seed = degree > 0 && degree <= 2 ? a.node.shelter * need : 0;
		// Leave a weaker request on the approach to a full bank.
		// The receiving cell still needs room for any transfer.
		seed = max(seed, hold * recess * lerp(.48, .95, need));
		seed = max(seed, refuge * lerp(.58, 1, need));
		// Keep the first lee row beside a crest supplied, even if it has
		// four links. Never seed a new request from another propagated path.
		seed = max(seed, .48 * hold * relay * saturate((6 - a.node.delta) / 6));
		a.node.supplyPath = (Feed > 0 && Supply > 0 && Pockets > 0) ? max(seed, upstream - .20) : 0;
	}
	else
	{
		a.node.limit = 0;
		a.node.supplyPath = 0;
		a.node.shelter = 0;
	}
	a.node.links = mask;
	Shaped[k] = a;
}
#	else
RWStructuredBuffer<SnowNode> Next : register(u0);
float turning(Exchange a, int2 d, float signOfPeak)
{
	Exchange outer = Field[SnowSlot(a.node.cell + d)];
	uint bit = d.x == 1 ? 1u : d.x == -1 ? 2u :
	                       d.y == 1      ? 4u :
	                                       8u;
	return (a.node.links & bit) ? max(0, signOfPeak * (a.node.delta - outer.node.delta)) : 0;
}
// Only connected pairs transfer. Compute each directed offer identically
// from both ends, allowing the receiver to reject it without deleting volume.
float4 transfer(Exchange src, Exchange dst, int2 d, out float fed, out float supplied, out float tailShare)
{
	bool diagonal = d.x * d.y != 0;
	tailShare = 0;
	float2 f = src.flux;
	float corner = min(abs(f.x), abs(f.y)) * Diagonal;
	float wind = diagonal ? (all(f * float2(d) > 0) ? corner : 0) : max(0, dot(f, float2(d)) - corner);
	// Narrow recesses can lose the diagonal link needed for direct wind transfer.
	if (!diagonal && dst.node.shelter > 0 && dot(f, float2(d)) > 0) {
		uint cornerBit = f.x > 0 ? (f.y > 0 ? 16u : 128u) : (f.y > 0 ? 64u : 32u);
		if (!(src.node.links & cornerBit))
			wind += corner * dst.node.shelter;
	}
	float relief = src.node.delta - dst.node.delta;
	float slope = relief + clamp(src.land - dst.land, -12, 12);
	float dist = diagonal ? STCellSize * diagonalScale : STCellSize;
	float angle = dist * Repose;
	float weight = diagonal ? .36 * Diagonal : 1;
	float slump = min(max(0, relief), max(0, slope - angle)) * min(.18, Dt * .65) * weight;
	// Round exposed peaks sooner than stable ramps. Leave a gently sloping
	// shoulder on the approach to the crest, even below the slump threshold.
	float rounding = 0;
	[branch] if (relief > .6 && Settling > 0)
	{
		float rise = max(0, min(relief, src.node.delta) - .48 * angle);
		float prominence = 0;
		if (!diagonal)
			prominence = max(turning(src, -d, 1), turning(dst, d, -1));
		float bend = max(0, min(relief, prominence) - .6);
		rounding = min(.09, Dt * .29 * Settling) * weight * max(bend, .32 * Spread * rise);
	}
	// Require shelter on both sides so gusts cannot flatten an exposed crest.
	if (!diagonal && relief > 0 && ObstacleHold > 0) {
		float leePair = smoothstep(shelterRange.x, shelterRange.y, -max(src.node.edge, dst.node.edge));
		float steep = max(0, relief - steepFraction * angle);
		float gust = saturate((length(f) + length(dst.flux)) / max(minFlow, Dt * .25));
		float settle = ObstacleHold * Pockets * Settling * leePair * gust * smoothstep(1, 5, src.node.delta);
		rounding += min(maxLeeTransfer, Dt * leeSettleRate) * settle * steep;
	}
	// A supported bank can keep a convex cap. Dampen curvature-driven
	// settling in the recess, retaining the full gravity and overflow terms.
	if (Persistence > 0 && src.node.edge < -.05) {
		uint routes = countbits(src.node.links & cardinalMask);
		float grip = pocketSupport(src.node, Persistence * ObstacleHold * Pockets * Retain) * (routes == 1 ? .68 : 0);
		// Keep the cap mobile at its limit and leave gravity, export and overflow independent.
		float deep = smoothstep(.72, .96, src.node.retention) * smoothstep(6, 12, src.node.delta);
		float space = smoothstep(.25, 2.5, src.node.limit - src.node.delta);
		grip *= 1 + .30 * saturate(PocketMode - 1) * deep * space;
		rounding *= 1 - grip;
	}
	float pull = diagonal ? 0 : max(0, dst.node.drawWeight - src.node.drawWeight);
	float strength = min(length(f), Dt * 1.35);
	float spare = saturate((src.node.delta + ErosionFraction * Depth - 1) / 4);
	float headroom = saturate((dst.node.limit - dst.node.delta) / 3);
	float driftFeed = min(strength * .55, Dt * .44) * pull * spare * headroom *
	                  smoothstep(-angle, -.45 * angle, slope);
	wind *= 1 - .72 * src.node.drawWeight;
	float gradient = dst.node.supplyPath - src.node.supplyPath;
	float direction = smoothstep(0, .20, gradient);
	float bank = smoothstep(1, 8, src.node.delta);
	float lee = max(src.node.shelter, .50 * src.node.drawWeight);
	float hold = Retain * lee * bank;
	float path = Supply * Feed * src.node.supplyPath;
	float protection = max(lee, path);
	float depleted = 1 - smoothstep(-.85, -.12, src.node.delta / max(.01, ErosionFraction * Depth));
	float guard = ErosionGuard * protection * depleted;
	// An established shoulder still feeds a more sheltered wall behind
	// it, even where the lee is broad enough to need no narrow path.
	float intoLee = smoothstep(0, .24, dst.node.retention - src.node.retention) * step(.01, dst.node.shelter);
	wind *= 1 - (1 - max(direction, intoLee)) * saturate(.65 * hold + .90 * guard + .62 * path);
	float route = diagonal ? 0 : Supply * Feed * direction;
	float reserve = smoothstep(2, 7, src.node.delta + ErosionFraction * Depth);
	// Divert a little more mobile snow into a supported recess when
	// wind crosses its mouth. Existing budget, headroom and slope still apply.
	float focus = ObstacleHold * Pockets * smoothstep(.12, .65, -dst.node.edge) * smoothstep(.10, .60, dst.node.supplyPath);
	float extra = min((.68 + .62 * focus) * strength, Dt * (.50 + .60 * focus)) * route * reserve * headroom *
	              smoothstep(-angle, -.45 * angle, slope);
	float shelterPath = Persistence * ObstacleHold * Pockets * path;
	wind *= 1 - .72 * Retain * smoothstep(.10, .60, shelterPath) * (1 - max(direction, intoLee));
	extra *= 1 + .48 * Persistence * ObstacleHold * Pockets * smoothstep(.05, .45, dst.node.supplyPath);
	// Apply the reserve to all wind routes including the short pocket feed.
	// Away from shelter this leaves the original erosion budget intact.
	float local = max(protection, Pockets * src.node.retention);
	float floorDepth = ErosionFraction * Depth;
	float protectedDepth = ErosionGuard * smoothstep(.05, .42, local) * min(2, .2 * floorDepth);
	float release = lerp(1, smoothstep(protectedDepth, protectedDepth + 2, src.node.delta + floorDepth), saturate(protectedDepth * 4));
	// Let the last part of the approach resupply a stronger lee before
	// imposing the full reserve. The main route retains its own floor.
	float inward = max(direction, intoLee);
	// Protect the foot of the bank from a second round of wind scour.
	// Stop drawing uphill as the approach nears the angle of repose.
	if (ObstacleHold > 0 && src.node.edge < -.05) {
		float apron = ObstacleHold * Pockets * Retain * smoothstep(.05, .24, src.node.retention) * smoothstep(.08, .55, src.node.supplyPath);
		wind *= 1 - .86 * apron * (1 - .85 * inward);
		float lip = apron * smoothstep(.36 * angle, .85 * angle, -relief);
		driftFeed *= 1 - lip;
		extra *= 1 - lip;
	}
	wind *= lerp(release, 1, inward);
	driftFeed *= lerp(release, 1, inward);
	extra *= release;
	// The near-ground wake can reverse, so follow ambient wind when extending a tail.
	if (Tails > 0 && src.node.edge < -.05 && relief > 0 && src.node.delta > 0) {
		float facing = saturate(dot(src.downwind, float2(d)) * (diagonal ? .70710678 : 1));
		float lower = smoothstep(0, 2, src.node.delta) * (1 - smoothstep(9, 19, src.node.delta));
		float slopeGate = smoothstep(0, 4, min(relief, slope));
		float leeSide = smoothstep(.05, .24, -src.node.edge) * (1 - smoothstep(.05, .30, dst.node.edge));
		float roomForTail = countbits(src.node.links & cardinalMask) <= 2 ? .18 : 1;
		float tail = Tails * Pockets * weight * roomForTail * leeSide * lower * slopeGate * facing * facing;
		tailShare = min(Dt * .09, .04 * src.node.delta) * tail;
		wind += tailShare;
	}
	float share = diagonal ? .08 * Diagonal : .25 - .08 * Diagonal;
	float available = max(0, src.node.delta + floorDepth);
	float budget = share * min(dst.room, available);
	if (OpenReserve > 0 && floorDepth > 0) {
		float open = openness(src.node);
		float fraction = open * (1 - .72 * path);
		float keep = OpenReserve * floorDepth * fraction;
		// A depleted hollow can still receive snow from its higher neighbour.
		float dstOpen = openness(dst.node);
		float deficit = max(0, keep - max(0, dst.node.delta + floorDepth)) * dstOpen;
		float mobile = max(0, available - keep + deficit);
		// Reduce pickup gradually above the reserve. The per-link shares
		// bound total wind export even if several neighbours request snow.
		float fade = lerp(1, smoothstep(0, max(.1, .26 * floorDepth), mobile), saturate(keep));
		fade = lerp(fade, 1, saturate(deficit));
		float carrying = wind + driftFeed + extra;
		float scale = keep > 0 ? min(fade, share * mobile / max(.000001, carrying)) : 1;
		wind *= scale;
		tailShare *= scale;
		driftFeed *= scale;
		extra *= scale;
		float thin = saturate((-dst.node.delta / floorDepth - .40) * 2.5);
		float level = smoothstep(.03, 1.6, relief) * smoothstep(-angle, -.45 * angle, slope);
		float refill = lerp(.12, .44, saturate(deficit));
		float spreadToLow = min(strength, Dt) * refill * thin * level * fraction *
		                    dstOpen * saturate(OpenReserve / .30) * weight;
		wind += min(spreadToLow, max(0, share * mobile - carrying * scale));
	}
	// An edge moving inward can leave a bank above its new limit.
	float excess = max(0, src.node.delta - src.node.limit);
	float pressure = max(0, excess - max(0, dst.node.delta - dst.node.limit));
	float returned = min(budget, weight * min(.14, Dt * .5) * pressure);
	float capacity = share * max(0, dst.node.limit - dst.node.delta);
	float allowance = max(0, min(budget, capacity) - returned);
	float regular = min(slump + wind + rounding, allowance);
	tailShare = min(tailShare, max(0, regular - (slump + rounding + wind - tailShare)));
	fed = min(driftFeed, allowance - regular);
	regular += fed;
	supplied = min(extra, max(0, allowance - regular));
	regular += supplied;
	return float4(regular + returned, min(regular, slump), min(rounding, max(0, regular - slump)), returned);
}
[numthreads(8, 8, 1)] void StepSnow(uint3 id : SV_DispatchThreadID) {
	uint index = SnowSlot(id.xy);
	Exchange a = Field[index];
	SnowNode node = a.node;
	node.downwind = a.downwind;
	node.tailIn = node.tailOut = 0;
	[branch] if (node.surfaceZ > STHeightFloor)
	{
		[loop] for (uint j = 0; j < 8; j++)
		{
			[branch] if (node.links & (1u << j))
			{
				int2 d = offsets[j];
				Exchange b = Field[SnowSlot(node.cell + d)];
				float fed, otherFed, supplied, otherSupply, tailIn, tailOut;
				float4 incoming = transfer(b, a, -d, fed, supplied, tailIn);
				float4 outgoing = transfer(a, b, d, otherFed, otherSupply, tailOut);
				node.tailIn += tailIn;
				node.tailOut += tailOut;
				node.supplyIn += supplied;
				node.feedIn += fed;
				node.loss += outgoing.x;
				node.gain += incoming.x;
				node.slump += incoming.y;
				node.roundedIn += incoming.z;
				node.returned += outgoing.w;
			}
		}
		node.delta += node.gain - node.loss;
		node.surfaceZ += node.gain - node.loss;
	}
	Next[index] = node;
}
#	endif
#endif
