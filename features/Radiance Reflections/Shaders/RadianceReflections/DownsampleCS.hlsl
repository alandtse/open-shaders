// Mirrors RadianceCascades/DownsampleCS.hlsl, so the reflections' radiance pyramid filters like the GI's
// without depending on that feature being loaded.
// Builds one mip of the radiance pyramid from the one below with a separable [1 3 3 1] / 8 tent,
// taken as four bilinear reads at +-0.75 source texels from the block centre. A box filter makes a
// bright pixel's footprint change shape as it crosses a coarse texel, which reads as light crawling
// when the camera pans; the tent keeps each mip close to a shift-invariant blur.
// Coverage sits in alpha and rgb is already multiplied by it, so averaging rgba keeps the weighting.
// Built with MOMENTS it filters the depth moments (view z, z^2) instead, with the same kernel, so
// each moment mip describes exactly the depths the matching radiance mip averaged.

#ifdef MOMENTS
#	define TYPE float2
#else
#	define TYPE float4
#endif

Texture2D<TYPE> Source : register(t0);
RWTexture2D<TYPE> Output : register(u0);
SamplerState samplerLinearClamp : register(s1);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	uint2 outputSize;
	Output.GetDimensions(outputSize.x, outputSize.y);
	if (any(dtid.xy >= outputSize))
		return;

	float2 sourceSize;
	Source.GetDimensions(sourceSize.x, sourceSize.y);
	const float2 centre = dtid.xy * 2.0 + 1.0;
	const float2 rcpSize = 1.0 / sourceSize;
	TYPE sum =Source.SampleLevel(samplerLinearClamp, (centre + float2(-0.75, -0.75)) * rcpSize, 0);
	sum += Source.SampleLevel(samplerLinearClamp, (centre + float2(0.75, -0.75)) * rcpSize, 0);
	sum += Source.SampleLevel(samplerLinearClamp, (centre + float2(-0.75, 0.75)) * rcpSize, 0);
	sum += Source.SampleLevel(samplerLinearClamp, (centre + float2(0.75, 0.75)) * rcpSize, 0);
	Output[dtid.xy] = 0.25 * sum;
}
