#include "SnowDeformation/BlanketRaise.hlsli"
#include "SnowDeformation/Coverage.hlsli"
#include "SnowDeformation/Surface.hlsli"
#include "SnowDeformation/UpdateParams.hlsli"

#define STAMP_WORDS 3
#define FLAG_FRESH 1
#define FLAG_CLEAR 2
#define FLAG_SEED 4

StructuredBuffer<int4> TileList : register(t3);
Texture2D<float2> FieldBefore : register(t5);
Texture2D<float2> CoarseField : register(t6);
SamplerState FieldSampler : register(s1);

RWTexture2D<float2> Field : register(u0);

static const float GroundShoulder[8] = { 0.4, 0.35, 0.15, 0.2, 0.45, 0.45, 0.35, 0.4 };
static const float GroundChurn[8] = { 1.0, 0.55, 0.4, 0.6, 0.5, 0.3, 0.4, 0.0 };
static const float GroundRimNoise[8] = { 1.0, 0.3, 0.6, 0.4, 0.5, 0.2, 0.5, 0.0 };
static const float GroundReposeSlope[8] = { 1.19175, 2.0, 0.67, 1.0, 1.4, 1.4, 1.3, 1.0 };
static const float GroundReposeRate[8] = { 1.0, 0.3, 1.5, 1.0, 0.5, 0.5, 0.7, 0.0 };

float2 BeforeAt(int2 texel)
{
	return FieldBefore.Load(int3(texel & (FIELD_TEXELS - 1), 0));
}

groupshared uint gsHits[STAMP_WORDS];

uint HashCell(int2 cell)
{
	uint2 q = uint2(cell) * uint2(1597334673u, 3812015801u);
	uint n = (q.x ^ q.y) * 1597334673u;
	n ^= n >> 15;
	return n * 2246822519u;
}

float ValueNoise(float2 position)
{
	float2 base = floor(position);
	float2 f = position - base;
	f = f * f * (3.0 - 2.0 * f);
	int2 cell = int2(base);
	float a = HashCell(cell) * (1.0 / 4294967296.0);
	float b = HashCell(cell + int2(1, 0)) * (1.0 / 4294967296.0);
	float c = HashCell(cell + int2(0, 1)) * (1.0 / 4294967296.0);
	float d = HashCell(cell + int2(1, 1)) * (1.0 / 4294967296.0);
	return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float FractalNoise(float2 worldPosition, float wavelength)
{
	const float2x2 turn = float2x2(0.7986, -0.6018, 0.6018, 0.7986);
	float2 position = worldPosition / wavelength;
	float noise = ValueNoise(position);
	position = mul(turn, position) * 2.03;
	noise += 0.5 * ValueNoise(position);
	return noise * (2.0 / 1.5) - 1.0;
}

float ChurnNoise(float2 worldPosition)
{
	float noise = FractalNoise(worldPosition, 12.0);
	noise *= abs(noise);
	return noise * (0.65 + 0.35 * FractalNoise(worldPosition, 70.0));
}

float2 SweptDelta(float2 position, float2 centre, float2 motion)
{
	float2 delta = position - centre;
	float lengthSquared = dot(motion, motion);
	float t = lengthSquared > 1e-4 ? saturate(dot(delta + motion, motion) / max(lengthSquared, 1e-4)) : 1.0;
	return delta + motion * (1.0 - t);
}

float StampDistance(float2 delta, float4 stamp, float4 shape)
{
	float halfLength = max(stamp.z, 1e-3);
	float2 forward = shape.z > 0.0 ? normalize(shape.xy) : float2(1.0, 0.0);
	float2 right = float2(-forward.y, forward.x);
	float halfWidth = shape.z > 0.0 ? max(shape.z, 1e-3) : halfLength;
	float2 normalized = float2(dot(delta, forward) / halfLength, dot(delta, right) / halfWidth);
	return length(normalized) * halfLength;
}

// Evaluate a single material using the existing stamp profile.
float GroundProfileForMaterial(SDMaterial material, uint kind, float distance, float halfLength, float rimSpan, float rimHeight, float stampDepth, float rimNoise, float churn)
{
	const float weight = SDMaterialWeight(material, kind);
	const float4 response = SurfaceResponse[kind];
	if (weight <= 0.0 || response.x <= 0.0)
		return 0.0;
	const float groundDistance = distance / max(response.y, 0.25);
	const float groundPress = 1.0 - smoothstep(halfLength * GroundShoulder[kind], halfLength, groundDistance);
	float groundRim = 0.0;
	if (rimHeight > 0.0 && rimSpan > 0.0) {
		const float u = (groundDistance - halfLength) / (groundDistance >= halfLength ? 2.0 * rimSpan : 0.5 * rimSpan);
		const float bump = saturate(1.0 - u * u);
		groundRim = rimHeight * bump * bump;
	}
	return weight * (groundRim * response.z * max(1.0 + Shape.y * GroundRimNoise[kind] * rimNoise, 0.0) -
						stampDepth * groundPress * response.x * max(1.0 + Shape.z * GroundChurn[kind] * churn, 0.0));
}

[numthreads(8, 8, 1)] void main(uint3 groupThreadID : SV_GroupThreadID, uint3 groupID : SV_GroupID, uint groupIndex : SV_GroupIndex) {
	const int4 entry = TileList[groupID.y];
	const uint2 slot = uint2(entry.x & 0xFF, (entry.x >> 8) & 0xFF);
	const uint flags = ((uint)entry.x >> 16) & 0xFF;
	const bool clear = (flags & FLAG_CLEAR) != 0;
	const bool fresh = (flags & FLAG_FRESH) != 0;
	const uint2 block = uint2(groupID.x & 7, groupID.x >> 3);
	const uint2 inTile = block * 8 + groupThreadID.xy;
	const uint2 texel = slot * TILE_TEXELS + inTile;

	const int2 tileCell = entry.yz * TILE_TEXELS;
	const int2 cell = tileCell + int2(inTile);
	const float cellSize = Control.z;
	const float2 windowPosition = float2(cell - OriginCell.xy) * cellSize;
	const float2 worldPosition = float2(cell) * cellSize;

	if (groupIndex < STAMP_WORDS)
		gsHits[groupIndex] = 0;
	GroupMemoryBarrierWithGroupSync();

	const float2 groupLow = float2(tileCell + int2(block * 8) - OriginCell.xy - 1) * cellSize;
	const float2 groupHigh = groupLow + 10.0 * cellSize;
	const uint count = clear ? 0 : min((uint)Control.y, (uint)MAX_STAMPS);
	for (uint candidate = groupIndex; candidate < count; candidate += 64) {
		const float4 bounds = StampBounds[candidate];
		// Support-only probes never modify the field. Reject them once per
		// candidate, before publishing the group mask.
		[branch] if (all(groupHigh >= bounds.xy) && all(groupLow <= bounds.zw))
		{
			if (StampSurface[candidate].w != -1.0)
				InterlockedOr(gsHits[candidate >> 5], 1u << (candidate & 31));
		}
	}
	GroupMemoryBarrierWithGroupSync();

	// All group barriers have completed. Clearing a tile always writes zero.
	[branch] if (clear)
	{
		Field[texel] = 0.0;
		return;
	}

	const bool seed = fresh && (flags & FLAG_SEED) != 0 && Options.z > 0.5;
	float2 previous = 0.0;
	[branch] if (!fresh)
		previous = BeforeAt(int2(texel));

	uint candidates = 0;
	[unroll] for (uint wordIndex = 0; wordIndex < STAMP_WORDS; ++wordIndex)
		candidates |= gsHits[wordIndex];

	const bool relax = !fresh && Options.w > 0.0;
	const bool checkEmpty = candidates == 0 && !seed && all(previous == 0.0);
	const bool cachedNeighbours = checkEmpty && relax;
	float2 n0 = 0.0, n1 = 0.0, n2 = 0.0, n3 = 0.0;

	// No stamp can write this group. A zero history stays zero unless
	// coarse seeding or repose from a nonzero neighbour can contribute.
	[branch] if (checkEmpty)
	{
		bool empty = true;
		[branch] if (cachedNeighbours)
		{
			const int2 p = int2(texel);
			n0 = BeforeAt(p + int2(-1, 0));
			n1 = BeforeAt(p + int2(1, 0));
			n2 = BeforeAt(p + int2(0, -1));
			n3 = BeforeAt(p + int2(0, 1));
			empty = all(n0 == 0.0) && all(n1 == 0.0) && all(n2 == 0.0) && all(n3 == 0.0);
		}
		[branch] if (empty)
		{
			Field[texel] = 0.0;
			return;
		}
	}

	const SDMaterial material = SDMaterialAt(worldPosition - MaterialOrigin.xy, MaterialOrigin.z, FieldSampler);
	bool blanketKnown;
	float procedural;
	const float raise = RawRaiseAt(worldPosition, FieldSampler, material, blanketKnown, procedural);
	const bool flatMode = BlanketShape.x <= 0.0 && Options.x > 0.5;
	const float flatSnow = flatMode ? procedural : 0.0;
	// Authored snow always has a response. Other material depths are zero
	// when disabled by the CPU; their radius/rim settings can remain nonzero.
	bool softGround = false;
	[unroll] for (uint kind = 1; kind < 7; ++kind)
		softGround = softGround || SurfaceResponse[kind].x > 0.0;
	const float4 snowResponse = SurfaceResponse[0];
	float weightSum = material.first.x * snowResponse.x;
	float terrainKeep = weightSum * snowResponse.w;
	float rimWeightSum = snowResponse.x > 0.0 ? material.first.x * snowResponse.z : 0.0;
	float rimKeep = rimWeightSum * snowResponse.w;
	float terrainSlope = weightSum * Shape.w;
	float terrainRepose = weightSum * GroundReposeRate[0];
	[branch] if (softGround)
	{
		[unroll] for (uint kind = 1; kind < 7; ++kind)
		{
			const float materialWeight = SDMaterialWeight(material, kind);
			const float4 response = SurfaceResponse[kind];
			const float weight = materialWeight * response.x;
			weightSum += weight;
			terrainKeep += weight * response.w;
			const float rimWeight = response.x > 0.0 ? materialWeight * response.z : 0.0;
			rimWeightSum += rimWeight;
			rimKeep += rimWeight * response.w;
			terrainSlope += weight * GroundReposeSlope[kind];
			terrainRepose += weight * GroundReposeRate[kind];
		}
	}
	const float invWeight = weightSum > 0.0 ? rcp(weightSum) : 0.0;
	const float2 retention = float2(SurfaceResponse[0].w, terrainKeep * invWeight);
	const float rimRetention = rimWeightSum > 0.0 ? rimKeep / rimWeightSum : 0.0;
	float2 height = 0.0;
	if (!fresh) {
		height = previous * float2(retention.x, previous.y > 0.0 ? rimRetention : retention.y);
	} else if (seed) {
		const float2 coarseCell = SDWrappedGridCell(windowPosition + Coarse.xy, float2(OriginCell.zw), (1.0 / Coarse.z), FIELD_TEXELS);
		height = CoarseField.SampleLevel(FieldSampler, SDGridUV(coarseCell, 1.0 / FIELD_TEXELS), 0);
	}

	// Do not reinterpret signed flat prints as raised-blanket history (or vice versa).
	if (BlanketShape.y > 0.5)
		height.x = 0.0;
	float2 target = 0.0;
	float churn = 0.0;
	float rimNoise = 0.0;
	float melt = 0.0;
	float meltFloor = 0.0;
	bool noiseReady = false;

	uint word = 0;
	uint hits = gsHits[0];
	[loop] for (;;)
	{
		[loop] while (hits == 0 && word + 1 < STAMP_WORDS)
			hits = gsHits[++word];
		if (hits == 0)
			break;
		const uint i = word * 32 + firstbitlow(hits);
		hits &= hits - 1;

		const float4 bounds = StampBounds[i];
		if (any(windowPosition < bounds.xy) || any(windowPosition > bounds.zw))
			continue;

		const float4 stamp = Stamps[i];
		const float4 shape = StampShape[i];
		const float4 motion = StampMotion[i];
		const float4 surface = StampSurface[i];
		if (surface.w == -1.0)
			continue;

		const float halfLength = max(stamp.z, 1e-3);
		const float distance = StampDistance(SweptDelta(windowPosition, stamp.xy, motion.xy), stamp, shape);
		const float press = 1.0 - smoothstep(halfLength * Control.w, halfLength, distance);

		[branch] if (surface.z > 0.5 && surface.z < 1.5)
		{
			const float meltHere = stamp.w * press;
			if (meltHere > melt) {
				melt = meltHere;
				meltFloor = shape.w * press;
			}
			continue;
		}

		float rim = 0.0;
		const float rimSpan = halfLength * Shape.x;
		[branch] if (shape.w > 0.0 && rimSpan > 0.0)
		{
			const float u = (distance - halfLength) / (distance >= halfLength ? 2.0 * rimSpan : 0.5 * rimSpan);
			const float bump = saturate(1.0 - u * u);
			rim = shape.w * bump * bump;
		}

		if (!noiseReady) {
			noiseReady = true;
			churn = Shape.z > 0.0 ? ChurnNoise(worldPosition) : 0.0;
			rimNoise = Shape.y > 0.0 ? FractalNoise(worldPosition, 9.0) : 0.0;
		}
		const bool wade = surface.w > 0.5;
		const float clearance = wade ? surface.w - 1.0 : motion.z;
		const float snowDepth = stamp.w * press * max(1.0 + Shape.z * churn, 0.0);
		const float snowRim = rim * max(1.0 + Shape.y * rimNoise, 0.0) * saturate(raise / max(BlanketShape.x, 0.001));
		const bool canCarve = wade || motion.w > 0.0;
		const float carve = canCarve ? max(raise - max(clearance, 0.0), 0.0) * press : 0.0;
		const float demand = carve + snowDepth;
		float blanketProfile = 0.0;
		if (raise > 0.0 && clearance < raise + 2.0)
			blanketProfile = demand > snowRim ? -min(demand - snowRim, raise) : snowRim - demand;
		else if (flatSnow > 0.0 && !wade && clearance <= 2.0)
			blanketProfile = flatSnow * (rim * max(1.0 + Shape.y * rimNoise, 0.0) - snowDepth);

		// Only a contact reaching the base can create new terrain displacement.
		const float reachBase = raise <= 0.0 ? 1.0 : (canCarve ? saturate((max(demand - snowRim, -height.x) - raise) / max(snowDepth, 0.001)) : 0.0);
		float terrainProfile = 0.0;
		if (!wade && clearance <= 2.0 && weightSum > 0.0 && (raise <= 0.0 || reachBase > 0.0)) {
			terrainProfile = GroundProfileForMaterial(material, 0, distance, halfLength, rimSpan, shape.w, stamp.w, rimNoise, churn);
			[branch] if (softGround && surface.z <= 1.5)
			{
				[unroll] for (uint kind = 1; kind < 7; ++kind)
					terrainProfile += GroundProfileForMaterial(material, kind, distance, halfLength, rimSpan, shape.w, stamp.w, rimNoise, churn);
			}
			terrainProfile *= reachBase * (1.0 - flatSnow);
		}
		if (abs(blanketProfile) > abs(target.x))
			target.x = blanketProfile;
		if (abs(terrainProfile) > abs(target.y))
			target.y = terrainProfile;
	}

	[unroll] for (uint channel = 0; channel < 2; ++channel)
	{
		if (target[channel] < 0.0 && target[channel] < height[channel])
			height[channel] = target[channel];
		else if (target[channel] > 0.0 && target[channel] > height[channel] && height[channel] >= 0.0)
			height[channel] = target[channel];
	}

	if (melt > 0.0 && Coarse.w > 0.0) {
		const float remains = pow(max(1.0 - melt, 0.0), Coarse.w);
		if (flatMode)
			height.x *= remains;
		else
			height.x = max(meltFloor, -raise) + (height.x - max(meltFloor, -raise)) * remains;
		// Melt the estimated snow share of the actual response, not its raw texture weight.
		const float snowShare = height.y > 0.0 ? (rimWeightSum > 0.0 ? material.first.x * SurfaceResponse[0].z / rimWeightSum : 0.0) : material.first.x * SurfaceResponse[0].x * invWeight;
		height.y *= lerp(1.0, remains, saturate(snowShare));
	}

	if (relax) {
		const float2 maxStep = cellSize * float2(Shape.w, terrainSlope * invWeight);
		[branch] if (!cachedNeighbours)
		{
			const int2 p = int2(texel);
			n0 = BeforeAt(p + int2(-1, 0));
			n1 = BeforeAt(p + int2(1, 0));
			n2 = BeforeAt(p + int2(0, -1));
			n3 = BeforeAt(p + int2(0, 1));
		}
		n0 *= float2(retention.x, n0.y > 0.0 ? rimRetention : retention.y);
		n1 *= float2(retention.x, n1.y > 0.0 ? rimRetention : retention.y);
		n2 *= float2(retention.x, n2.y > 0.0 ? rimRetention : retention.y);
		n3 *= float2(retention.x, n3.y > 0.0 ? rimRetention : retention.y);
		float2 pull = sign(n0 - height) * max(abs(n0 - height) - maxStep, 0.0);
		pull += sign(n1 - height) * max(abs(n1 - height) - maxStep, 0.0);
		pull += sign(n2 - height) * max(abs(n2 - height) - maxStep, 0.0);
		pull += sign(n3 - height) * max(abs(n3 - height) - maxStep, 0.0);
		const float2 reposeStep = saturate(Options.w * float2(BlanketShape.y > 0.5 ? 0.0 : 1.0, terrainRepose * invWeight));
		height += pull * 0.25 * reposeStep * float2(target.x == 0.0 ? 1.0 : 0.0, target.y == 0.0 ? 1.0 : 0.0);
	}

	// Only measured physical loss can erase history. Never clamp to the camera fade.
	if (flatMode) {
		if (blanketKnown && flatSnow <= 0.0)
			height.x = 0.0;
		else
			height.x = clamp(height.x, -64.0 * (1.0 + Shape.z), 64.0 * (1.0 + Shape.y));
	} else if (blanketKnown)
		height.x = raise > 0.0 ? max(height.x, -raise) : 0.0;
	else if (BlanketShape.x <= 0.0)
		height.x = 0.0;
	height.y = clamp(height.y, -64.0 * (1.0 + Shape.z) * weightSum, 64.0 * (1.0 + Shape.y) * rimWeightSum);
	Field[texel] = height;
}
