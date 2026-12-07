// Builds one mip of the closest-depth pyramid the trace marches through from the one below.

Texture2D<float> Source : register(t0);
RWTexture2D<float> Output : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	uint2 outputSize, sourceSize;
	Output.GetDimensions(outputSize.x, outputSize.y);
	Source.GetDimensions(sourceSize.x, sourceSize.y);
	if (any(dtid.xy >= outputSize))
		return;

	const uint2 base = dtid.xy * 2;
	const uint2 last = sourceSize - 1;
	const uint2 extent = uint2(
		(sourceSize.x & 1) && dtid.x == outputSize.x - 1 ? 3 : 2,
		(sourceSize.y & 1) && dtid.y == outputSize.y - 1 ? 3 : 2);
	float closest = 1.0;
	[unroll] for (uint y = 0; y < 3; ++y)
		[unroll] for (uint x = 0; x < 3; ++x)
			if (x < extent.x && y < extent.y)
				closest = min(closest, Source[min(base + uint2(x, y), last)]);
	Output[dtid.xy] = closest;
}
