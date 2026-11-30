#include "SnowDeformation/Common.hlsli"
#if defined(SD_STATIC)
#include "SnowDeformation/StaticDraw.hlsli"

// Conservative: any triangle overlapping the impression window keeps the
// original detail budget. Smooth blankets outside that window need much less.
bool SDStaticTouchesField(float2 low,float2 high)
{
    uint2 dims;
    StaticImpression.GetDimensions(dims.x,dims.y);
    float2 worldOffset=StaticDrawOffset.xy+StaticEye.xy;
    float2 fieldLow=StaticOrigin.xy-StaticTuning.w;
    float2 fieldHigh=StaticOrigin.xy+(float2(dims)+1)*StaticTuning.w;
    return all(high+worldOffset>=fieldLow)&&all(low+worldOffset<=fieldHigh);
}

float SDStaticFineFactor(float3 a,float3 b,uint eye)
{
    float distance=length((a+b)*0.5-EYE_VALUE(EyePosition,eye).xyz);
    return clamp(length(b-a)*min(TessParams.y,DetailParams.x*DetailParams.y/max(distance,1.0)),1.0,TessParams.x);
}
#endif

float EdgeFactor(float3 a, float3 b, uint eye)
{
	[flatten] if (a.x > b.x || (a.x == b.x && (a.y > b.y || (a.y == b.y && a.z > b.z))))
	{
		float3 swap = a;
		a = b;
		b = swap;
	}

	#if defined(SD_STATIC)
    const float fine=SDStaticFineFactor(a,b,eye);
    if(SDStaticTouchesField(min(a.xy,b.xy),max(a.xy,b.xy))) return fine;
    uint2 dims; StaticDepth.GetDimensions(dims.x,dims.y);
    float2 dx=mul(StaticClipToCapture,float4(2.0/dims.x,0,0,0)).xy;
    float2 dy=mul(StaticClipToCapture,float4(0,-2.0/dims.y,0,0)).xy;
    float spacing=max(min(length(dx),length(dy))*0.5,0.01);
    // Never undersample a long edge just because its endpoints look smooth.
    uint steps=max(1u,(uint)ceil(length(b.xy-a.xy)/spacing));
    if(steps>8) return fine;
    float maxRaise=0;
    [loop] for(uint i=0;i<=steps;++i) {
        float3 p=lerp(a,b,float(i)/steps)+StaticDrawOffset.xyz;
        float3 surface; float2 gradient; float edge,confidence;
        if(!SDMatchStaticSurface(StaticDepth,StaticClass,StaticPlane,p,dims,StaticCaptureToClip,StaticClipToCapture,StaticTuning.z,surface,gradient,edge,confidence)) return fine;
        float raise=SDLookupRaise(p,dims,gradient);
        if(confidence<0.999 || (raise>0.001 && edge<1.5*raise+spacing)) return fine;
        maxRaise=max(maxRaise,raise);
    }
    if(maxRaise<=0.001) return 1.0;
    return max(1.0,fine*0.25);
#else
    precise float2 windowA = ToWindow(a, eye);
	precise float2 windowB = ToWindow(b, eye);
	precise float2 windowQuarter = lerp(windowA, windowB, 0.25);
	precise float2 windowHalf = lerp(windowA, windowB, 0.5);
	precise float2 windowThreeQuarter = lerp(windowA, windowB, 0.75);
	float activity = max(max(ActivityAt(windowA), ActivityAt(windowB)),
		max(ActivityAt(windowQuarter), max(ActivityAt(windowHalf), ActivityAt(windowThreeQuarter))));
	float blanket = max(max(BlanketAt(windowA), BlanketAt(windowB)), BlanketAt(windowHalf));

	precise float factor = 1.0;
	[branch] if (activity > 0.0 || blanket > 0.01)
	{
		precise float distance = length((a + b) * 0.5 - EYE_VALUE(EyePosition, eye).xyz);
		precise float range = max(1.0, distance * TessParams.z);
		precise float edge = length(b - a);
		precise float pixelsPerUnit = DetailParams.x / max(distance, 1.0);
		precise float fineFactor = clamp(edge * min(TessParams.y, pixelsPerUnit * DetailParams.y), 1.0, TessParams.x);
		precise float blanketFactor = blanket > 0.01 ? clamp(edge * BlanketParams.w / range, 1.0, TessParams.x) : 1.0;
		factor = lerp(blanketFactor, fineFactor, saturate(activity * min(RangeParams.w, pixelsPerUnit * DetailParams.z)));
	}
	return factor;
#endif
}

bool IsPatchCulled(float4 p0, float4 p1, float4 p2, uint eye)
{
	float4 depthColumn = EYE_VALUE(DepthColumn, eye);
	precise float4 lower = depthColumn * -RangeParams.x;
	precise float4 upper = depthColumn * RangeParams.y;
	precise float4 corners[6] = { p0 + lower, p0 + upper, p1 + lower, p1 + upper, p2 + lower, p2 + upper };

	float4 outside = 1.0;
	bool inFront = true;
	[unroll] for (uint i = 0; i < 6; i++)
	{
		float4 corner = corners[i];
		inFront = inFront && corner.w > 0.0;
		outside *= float4(corner.x > corner.w, corner.x<-corner.w, corner.y> corner.w, corner.y < -corner.w);
	}
	return inFront && any(outside);
}

PatchConstants PatchConstantFunction(InputPatch<ControlPoint, 3> patch)
{
	PatchConstants output;
	output.Edges[0] = 0.0;
	output.Edges[1] = 0.0;
	output.Edges[2] = 0.0;
	output.Inside = 0.0;

#if defined(VR)
	uint eye = PatchEyeOf(patch[0], patch[1], patch[2]);
	output.Eye = eye;
#else
	uint eye = 0;
#endif
	float4 c0 = UndoVRRemap(patch[0].Position, eye);
	float4 c1 = UndoVRRemap(patch[1].Position, eye);
	float4 c2 = UndoVRRemap(patch[2].Position, eye);

	[branch] if (!IsPatchCulled(c0, c1, c2, eye))
	{
		float3 p0 = ToCameraRelative(c0, eye);
		float3 p1 = ToCameraRelative(c1, eye);
		float3 p2 = ToCameraRelative(c2, eye);

		output.Edges[0] = EdgeFactor(p1, p2, eye);
		output.Edges[1] = EdgeFactor(p2, p0, eye);
		output.Edges[2] = EdgeFactor(p0, p1, eye);
		output.Inside = max(output.Edges[0], max(output.Edges[1], output.Edges[2]));
#if defined(SD_STATIC)
        if(SDStaticTouchesField(min(p0.xy,min(p1.xy,p2.xy)),max(p0.xy,max(p1.xy,p2.xy))))
            output.Inside=max(output.Inside,max(SDStaticFineFactor(p0,p1,eye),max(SDStaticFineFactor(p1,p2,eye),SDStaticFineFactor(p2,p0,eye))));
#endif
	}
	return output;
}

[domain("tri")]
	[partitioning("fractional_odd")]
	[outputtopology("triangle_cw")]
	[outputcontrolpoints(3)]
	[patchconstantfunc("PatchConstantFunction")]
	[maxtessfactor(64.0)] ControlPoint
	main(InputPatch<ControlPoint, 3> patch, uint id : SV_OutputControlPointID) {
		return patch[id];
	}
