#include "SnowDeformation/StaticContact.hlsli"
Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> SurfacePlane : register(t2);
RWTexture2D<float4> Contacts : register(u0);

bool CapsuleContact(float3 axis,float radius,out float3 support,out float2 gradient)
{
    support=0; gradient=0;
    float z; uint kind;
    if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,axis.xy,z,gradient,kind)) return false;
    float nz=rsqrt(1+dot(gradient,gradient));
    float clearance=(axis.z-z)*nz-radius;
    if(clearance < -4.0 || clearance > 2.0) return false;
    // Closest sphere support on the local inclined plane, not its vertical bottom.
    float2 xy=axis.xy+gradient*(radius*nz);
    float expected=z+dot(gradient,xy-axis.xy);
    float2 g;
    if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,xy,z,g,kind) || abs(z-expected)>StaticTuning.x) return false;
    support=float3(xy,z);
    gradient=g;
    return true;
}

// Test the whole translated contact path. A previous airborne or disconnected
// contact must never create a sweep. Rotating capsules are deliberately not swept.
float2 ValidatedMotion(float3 axis,float radius,float3 support,float2 gradient,float3 motion)
{
    if(dot(motion,motion)<1e-6) return 0;
    uint steps=clamp((uint)ceil(length(motion.xy)/2.0),1u,64u);
    float3 previous=support;
    float2 previousGradient=gradient;
    [loop] for(uint j=1;j<=steps;++j) {
        float t=float(j)/steps;
        float3 candidate; float2 g;
        if(!CapsuleContact(axis-motion*t,radius,candidate,g) ||
           length(candidate.xy-(support.xy-motion.xy*t))>2.0 ||
           !SDContactCompatible(previous,previousGradient,candidate,g)) return 0;
        previous=candidate;
        previousGradient=g;
    }
    return support.xy-previous.xy;
}

// Refine both ends of the selected contiguous run to sub-sample accuracy.
void RefineEndpoint(float3 a,float3 b,float radius,float insideT,float outsideT,inout float3 support)
{
    float2 gradient; float z; uint kind;
    if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,support.xy,z,gradient,kind)) return;
    [unroll] for(uint k=0;k<4;++k) {
        float t=(insideT+outsideT)*0.5;
        float3 candidate; float2 g;
        if(CapsuleContact(lerp(a,b,t),radius,candidate,g) && SDContactCompatible(support,gradient,candidate,g)) {
            support=candidate; gradient=g; insideT=t;
        } else outsideT=t;
    }
}

[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint i=id.x;
    if(id.y!=0 || i>=96) return;
    Contacts[uint2(i,0)]=0;
    Contacts[uint2(i,1)]=0;
    Contacts[uint2(i,2)]=0;
    Contacts[uint2(i,3)]=0;
    if(i>=(uint)StampControl.x) return;
    float4 footprintPoint=StampPoints[i], shape=StampShapes[i];
    float3 support=0;
    float2 gradient=0;
    float2 motion=0;
    float radius=StampCapsuleA[i].w;
    if(radius>0) {
        float3 a=StampCapsuleA[i].xyz,b=StampCapsuleB[i].xyz;
        // A bounded, adaptive sample count; keep only the longest contiguous
        // support interval. Never bridge a step or join unrelated contact runs.
        uint steps=clamp((uint)ceil(length(b-a)/2.0),1u,64u);
        float3 runStart=0,runEnd=0,bestStart=0,bestEnd=0;
        float2 runGradient=0;
        int runCount=0,bestCount=0;
        uint runFirst=0,bestFirst=0,bestLast=0;
        [loop] for(uint j=0;j<=steps;++j) {
            float3 samplePoint; float2 g;
            if(!CapsuleContact(lerp(a,b,float(j)/steps),radius,samplePoint,g)) { runCount=0; continue; }
            if(runCount==0 || !SDContactCompatible(runEnd,runGradient,samplePoint,g)) {
                runStart=samplePoint; runCount=0; runFirst=j;
            }
            runEnd=samplePoint; runGradient=g; ++runCount;
            if(runCount>bestCount) { bestCount=runCount; bestStart=runStart; bestEnd=runEnd; bestFirst=runFirst; bestLast=j; }
        }
        if(bestCount==0) return;
        if(bestFirst>0) RefineEndpoint(a,b,radius,float(bestFirst)/steps,float(bestFirst-1)/steps,bestStart);
        if(bestLast<steps) RefineEndpoint(a,b,radius,float(bestLast)/steps,float(bestLast+1)/steps,bestEnd);
        support=(bestStart+bestEnd)*0.5;
        float z; uint kind;
        if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,support.xy,z,gradient,kind) || abs(z-support.z)>StaticTuning.x) return;
        support.z=z;
        float2 span=bestEnd.xy-bestStart.xy;
        float spanLength=length(span);
        footprintPoint.w=radius+spanLength*0.5;
        shape.z=radius;
        if(spanLength>1e-3) shape.xy=span/spanLength;
        else if(dot(shape.xy,shape.xy)<1e-6) shape.xy=float2(1,0);
        // Keep the existing CPU stylized boot aspect only for round contacts.
        if(StampCapsuleB[i].w>0.5 && spanLength<=radius*0.5 && StampShapes[i].z>0) {
            footprintPoint.w=radius*1.3;
            shape.z=footprintPoint.w*0.5;
            if(dot(StampShapes[i].xy,StampShapes[i].xy)>1e-6) shape.xy=normalize(StampShapes[i].xy);
        }
        if(StampMotion[i].w>0.5) motion=ValidatedMotion(lerp(a,b,float(bestFirst+bestLast)*0.5/steps),radius,support,gradient,StampMotion[i].xyz);
    } else {
        float z; uint kind;
        if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,footprintPoint.xy,z,gradient,kind) || footprintPoint.z-z < -4.0 || footprintPoint.z-z > 2.0) return;
        support=float3(footprintPoint.xy,z);
    }
    footprintPoint.xyz=support;
    Contacts[uint2(i,0)]=footprintPoint;
    Contacts[uint2(i,1)]=shape;
    Contacts[uint2(i,2)]=float4(StampRims[i].x,gradient,1);
    Contacts[uint2(i,3)]=float4(motion,0,0);
}
