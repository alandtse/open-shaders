#include "SnowDeformation/Common.hlsli"
#if defined(SD_STATIC)
#include "SnowDeformation/StaticDraw.hlsli"
Texture2D<float4> StaticSummary : register(t17);

// Conservative active-tile AABB test including the bilinear filtering margin.
bool SDStaticTouchesField(float2 low,float2 high)
{
    float2 worldOffset=StaticDrawOffset.xy+StaticEye.xy;
    float tileSize=StaticTuning.w*SD_STATIC_TILE_SIZE;
    int2 origin=SDStaticTileOrigin(StaticOrigin.xy,StaticTuning.w);
    int2 lo=max(int2(floor((low+worldOffset-StaticTuning.w)/tileSize)),origin);
    int2 hi=min(int2(floor((high+worldOffset+StaticTuning.w)/tileSize)),origin+SD_STATIC_TILE_COUNT-1);
    if(any(lo>hi)) return false;
    // Large patches keep the conservative detail budget rather than issuing
    // an unbounded tile scan from every hull invocation.
    if((hi.x-lo.x+1)*(hi.y-lo.y+1)>16) return true;
    [loop] for(int y=lo.y;y<=hi.y;++y)
        [loop] for(int x=lo.x;x<=hi.x;++x)
            if(StaticActivity.Load(int3(SDStaticTileSlot(int2(x,y)),0))!=0) return true;
    return false;
}

// Classify an entire projected edge/triangle bounding box rather than
// probing the original surface at every half-texel along a long edge.
// 0=certified empty, 1=potentially smooth, 2=detail required.
uint SDStaticDetail(float3 a,float3 b,float3 c,bool edgeOnly)
{
    uint2 dims; StaticDepth.GetDimensions(dims.x,dims.y);
    float2 ta,tb,tc;
    if(!SDProjectPixel(a+StaticDrawOffset.xyz,StaticCaptureToClip,dims,ta) ||
       !SDProjectPixel(b+StaticDrawOffset.xyz,StaticCaptureToClip,dims,tb) ||
       !SDProjectPixel(c+StaticDrawOffset.xyz,StaticCaptureToClip,dims,tc)) return 2;
    int2 lo=max(int2(floor(min(ta,min(tb,tc))))-1,0)/SD_STATIC_SUMMARY_TILE;
    int2 hi=min(int2(ceil(max(ta,max(tb,tc))))+1,int2(dims)-1)/SD_STATIC_SUMMARY_TILE;
    // Bounded conservative fallback for exceptionally large triangles.
    if((hi.x-lo.x+1)*(hi.y-lo.y+1)>64) return 2;
    float4 range=float4(1e20,0,1e20,1);
    [loop] for(int y=lo.y;y<=hi.y;++y) [loop] for(int x=lo.x;x<=hi.x;++x) {
        float4 tile=StaticSummary.Load(int3(x,y,0));
        range=float4(min(range.x,tile.x),max(range.y,tile.y),min(range.z,tile.z),min(range.w,tile.w));
    }
    if(range.y<=0.001) return 0;
    if(range.w<0.5 || range.y-range.x>0.25 || range.z<1.5*range.y) return 2;
    // The summary does not prove that this mesh belongs to the topmost
    // surface. Confirm the corners, midpoints and centre before reducing.
    float3 points[7]={a,b,(a+b)*0.5,c,(b+c)*0.5,(c+a)*0.5,(a+b+c)/3.0};
    [loop] for(uint i=0;i<(edgeOnly?3u:7u);++i) {
        float3 surface; float2 gradient; float edge,confidence;
        if(!SDMatchStaticSurface(StaticDepth,StaticClass,StaticPlane,points[i]+StaticDrawOffset.xyz,dims,StaticCaptureToClip,StaticClipToCapture,StaticTuning.z,surface,gradient,edge,confidence) || confidence<0.999) return 2;
    }
    return 1;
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
    const uint detail=SDStaticDetail(a,b,b,true);
    if(detail==0) return 1.0;
    if(detail==2) return fine;
    // Same inexpensive projected blanket spacing as the landscape path.
    float distance=length((a+b)*0.5-EYE_VALUE(EyePosition,eye).xyz);
    float blanket=clamp(length(b-a)*BlanketParams.w/max(1.0,distance*TessParams.z),1.0,TessParams.x);
    return min(fine,blanket);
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
        float fineInside=max(SDStaticFineFactor(p0,p1,eye),max(SDStaticFineFactor(p1,p2,eye),SDStaticFineFactor(p2,p0,eye)));
        if(output.Inside<fineInside && (SDStaticTouchesField(min(p0.xy,min(p1.xy,p2.xy)),max(p0.xy,max(p1.xy,p2.xy))) || SDStaticDetail(p0,p1,p2,false)==2))
            output.Inside=fineInside;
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
