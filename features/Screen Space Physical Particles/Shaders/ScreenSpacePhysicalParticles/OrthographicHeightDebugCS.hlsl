Texture2D<float> SourceHeight : register(t0);
RWTexture2D<float4> Output : register(u0);

cbuffer Debug : register(b0)
{
	float BottomZ;
	float TopZ;
	float MissingHeight;
	float PreviewMode;
};

[numthreads(8, 8, 1)] void Main(uint3 dispatchID : SV_DispatchThreadID) {
	uint outputWidth, outputHeight;
	Output.GetDimensions(outputWidth, outputHeight);
	if (dispatchID.x >= outputWidth || dispatchID.y >= outputHeight)
		return;

	uint sourceWidth, sourceHeight;
	SourceHeight.GetDimensions(sourceWidth, sourceHeight);
	float2 outputUV = (float2(dispatchID.xy) + 0.5f) / float2(outputWidth, outputHeight);
	float2 sourceUV = outputUV;
	uint2 sourcePixel = min(
		uint2(sourceUV * float2(sourceWidth, sourceHeight)),
		uint2(sourceWidth - 1u, sourceHeight - 1u));
	float height = SourceHeight.Load(int3(sourcePixel, 0));
	if (!isfinite(height) || height <= MissingHeight + 1.0f) {
		Output[dispatchID.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
		return;
	}

	if (PreviewMode > 1.5f) {
		float relativeHeight = height - TopZ;
		float scale = max((TopZ - BottomZ) * 0.5f, 1.0f);
		float gray = 0.55f + 0.4f * relativeHeight / (abs(relativeHeight) + scale);
		Output[dispatchID.xy] = float4(gray.xxx, 1.0f);
		return;
	}

	if (PreviewMode > 0.5f) {
		float range = TopZ - BottomZ;
		float value = range > 0.5f ? saturate((height - BottomZ) / range) : 0.5f;
		float gray = range > 0.5f ? lerp(0.2f, 1.0f, value) : 0.65f;
		Output[dispatchID.xy] = float4(gray.xxx, 1.0f);
		return;
	}

	float verticalRange = max(TopZ - BottomZ, 1.0f);
	float depthBelowTop = clamp(TopZ - height, 0.0f, verticalRange);
	float normalizedDepth = log2(1.0f + depthBelowTop) / log2(1.0f + verticalRange);
	float visibleHeight = 1.0f - saturate(normalizedDepth);
	Output[dispatchID.xy] = float4(visibleHeight.xxx, 1.0f);
}
