struct SnowNode
{
	int2 cell;
	float delta, surfaceZ;
	uint2 activity;
	float loss, gain;
	// Signed obstacle exposure (+windward, -lee), slump received, wind speed, retained snow.
	float edge, slump, speed, retention;
	uint reason, links;
	float ground, roundedIn;
	float limit, returned;       // Local deposition ceiling and excess sent to neighbours.
	float limitChange, shelter;  // Difference from 16 and strength of local lee capture.
	float drawWeight, feedIn;    // Narrow-pocket demand and accepted wind transfer this tick.
	float2 downwind;
	float tailIn, tailOut;
	float supplyPath, supplyIn;  // Demand on connected ground and accepted supply this update.
};
uint SnowSlot(int2 cell) { return (cell.x & 255) + 256 * (cell.y & 255); }
