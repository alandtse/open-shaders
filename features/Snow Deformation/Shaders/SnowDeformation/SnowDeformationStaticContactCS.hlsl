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
// contact must never create a sweep. Rotation is resolved separately.
float2 ValidatedMotion(float3 axis,float radius,float3 support,float2 gradient,float3 motion)
{
    if(dot(motion,motion)<1e-6) return 0;
    uint steps=max(1u,(uint)ceil(length(motion)/max(0.25,min(2.0,radius*0.5))));
    if(steps>64) return 0;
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

bool ResolveCapsule(float3 a,float3 b,float radius,float bootFlag,float4 baseShape,
    inout float4 footprintPoint,inout float4 shape,out float3 support,out float2 gradient,out float3 axisContact)
{
    support=0; gradient=0; axisContact=0;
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
        if(bestCount==0) return false;
        if(bestFirst>0) RefineEndpoint(a,b,radius,float(bestFirst)/steps,float(bestFirst-1)/steps,bestStart);
        if(bestLast<steps) RefineEndpoint(a,b,radius,float(bestLast)/steps,float(bestLast+1)/steps,bestEnd);
        support=(bestStart+bestEnd)*0.5;
        float z; uint kind;
        if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,support.xy,z,gradient,kind) || abs(z-support.z)>StaticTuning.x) return false;
        support.z=z;
        float2 span=bestEnd.xy-bestStart.xy;
        float spanLength=length(span);
        footprintPoint.w=radius+spanLength*0.5;
        shape.z=radius;
        if(spanLength>1e-3) shape.xy=span/spanLength;
        else if(dot(shape.xy,shape.xy)<1e-6) shape.xy=float2(1,0);
        // Keep the existing CPU stylized boot aspect only for round contacts.
        if(bootFlag>0.5 && spanLength<=radius*0.5 && baseShape.z>0) {
            footprintPoint.w=radius*1.3;
            shape.z=footprintPoint.w*0.5;
            if(dot(baseShape.xy,baseShape.xy)>1e-6) shape.xy=normalize(baseShape.xy);
        }
        axisContact=lerp(a,b,float(bestFirst+bestLast)*0.5/steps);
        return true;
}

float4 ContactBounds(float4 p,float4 shape,float2 motion)
{
    float extent=max(p.w,shape.z)*1.5;
    return float4(min(p.xy,p.xy-motion)-extent,max(p.xy,p.xy-motion)+extent);
}

// Shortest rigid orientation interpolation, retaining capsule length.
float3 RotateAxis(float3 a,float3 b,float angle,float t)
{
    if(angle<1e-4) return a;
    float denom=sin(angle);
    return (sin((1-t)*angle)*a+sin(t*angle)*b)/denom;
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
    Contacts[uint2(i,4)]=0;
    if(i>=(uint)StampControl.x) return;
    float4 footprintPoint=StampPoints[i], shape=StampShapes[i];
    float3 support=0;
    float2 gradient=0;
    float2 motion=0;
    float radius=StampCapsuleA[i].w;
    if(radius>0) {
        float3 a=StampCapsuleA[i].xyz,b=StampCapsuleB[i].xyz;
        float3 axisContact;
        if(!ResolveCapsule(a,b,radius,StampCapsuleB[i].w,StampShapes[i],footprintPoint,shape,support,gradient,axisContact)) return;
        if(StampMotion[i].w==1.0) motion=ValidatedMotion(axisContact,radius,support,gradient,StampMotion[i].xyz);
    } else {
        float z; uint kind;
        if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,footprintPoint.xy,z,gradient,kind) || footprintPoint.z-z < -4.0 || footprintPoint.z-z > 2.0) return;
        support=float3(footprintPoint.xy,z);
    }
    footprintPoint.xyz=support;
    Contacts[uint2(i,0)]=footprintPoint;
    Contacts[uint2(i,1)]=shape;
    Contacts[uint2(i,2)]=float4(StampRims[i].x,gradient,1);
    float4 bounds=ContactBounds(footprintPoint,shape,motion);
    uint samples=0;
    if(radius>0 && StampMotion[i].w==2.0) {
        float3 a=StampCapsuleA[i].xyz,b=StampCapsuleB[i].xyz;
        float3 oldA=StampPreviousA[i].xyz,oldB=StampPreviousB[i].xyz;
        float3 currentCentre=(a+b)*0.5,oldCentre=(oldA+oldB)*0.5;
        float len=length(b-a),oldLen=length(oldB-oldA);
        if(len>1e-3 && abs(len-oldLen)<=0.01 && oldLen>1e-3) {
            float3 axis=(b-a)/len,oldAxis=(oldB-oldA)/oldLen;
            // The two ends of a capsule are interchangeable. Use the
            // equivalent shortest orientation to avoid artificial flips.
            if(dot(axis,oldAxis)<0) oldAxis=-oldAxis;
            float angle=acos(clamp(dot(axis,oldAxis),-1.0,1.0));
            float travel=length(currentCentre-oldCentre)+0.5*len*angle;
            float spacing=max(0.25,min(2.0,radius*0.5));
            uint steps=max(1u,(uint)ceil(travel/spacing));
            // Do not silently undersample a fast rotation. If it exceeds
            // the bounded budget, stamp only the current validated pose.
            if(steps<=SD_ROTATION_SAMPLES) {
                float3 lastSupport=support;
                float2 lastGradient=gradient;
                float4 sweepBounds=bounds;
                bool valid=true;
                [loop] for(uint j=1;j<=steps;++j) {
                    float t=float(j)/steps;
                    float3 centre=lerp(currentCentre,oldCentre,t);
                    float3 halfAxis=RotateAxis(axis,oldAxis,angle,t)*(len*0.5);
                    float4 posePoint=StampPoints[i],poseShape=StampShapes[i];
                    float3 poseSupport,poseAxis;
                    float2 poseGradient;
                    if(!ResolveCapsule(centre-halfAxis,centre+halfAxis,radius,StampCapsuleB[i].w,StampShapes[i],posePoint,poseShape,poseSupport,poseGradient,poseAxis) ||
                       !SDContactCompatible(lastSupport,lastGradient,poseSupport,poseGradient) ||
                       length(poseSupport-lastSupport)>max(4.0,radius)) { valid=false; break; }
                    posePoint.xyz=poseSupport;
                    uint row=SD_ROTATION_FIRST_ROW+(j-1)*3;
                    Contacts[uint2(i,row)]=posePoint;
                    Contacts[uint2(i,row+1)]=poseShape;
                    Contacts[uint2(i,row+2)]=float4(StampRims[i].x,poseGradient,1);
                    float4 poseBounds=ContactBounds(posePoint,poseShape,0);
                    sweepBounds=float4(min(sweepBounds.xy,poseBounds.xy),max(sweepBounds.zw,poseBounds.zw));
                    lastSupport=poseSupport;
                    lastGradient=poseGradient;
                }
                if(valid) { samples=steps; bounds=sweepBounds; }
            }
        }
    }
    Contacts[uint2(i,3)]=float4(motion,float(samples),0);
    Contacts[uint2(i,4)]=bounds;
}
