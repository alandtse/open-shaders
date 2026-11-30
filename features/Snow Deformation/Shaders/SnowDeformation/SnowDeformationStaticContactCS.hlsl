#include "SnowDeformation/StaticContact.hlsli"
Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> SurfacePlane : register(t2);
Texture2D<float> Raise : register(t3);
RWTexture2D<float4> Contacts : register(u0);
#define SD_CONVEX_SAMPLES 26u
struct ConvexData {
    float4 origin,rotation,previousOrigin,previousRotation;
    float4 points[SD_CONVEX_SAMPLES];
};
StructuredBuffer<ConvexData> Convex : register(t4);

float3 RotateConvex(float3 p,float4 q)
{
    return p+2*cross(q.xyz,cross(q.xyz,p)+q.w*p);
}
float4 InterpolateRotation(float4 a,float4 b,float t)
{
    float d=dot(a,b);
    if(d<0) { b=-b; d=-d; }
    float angle=acos(saturate(d));
    if(angle<1e-3) return normalize(lerp(a,b,t));
    return (sin((1-t)*angle)*a+sin(t*angle)*b)/sin(angle);
}

bool ConvexSurfacePath(float3 a,float2 ga,float3 b,float2 gb)
{
    if(!SDContactCompatible(a,ga,b,gb)) return false;
    uint steps=max(1u,(uint)ceil(length(b.xy-a.xy)/2.0));
    if(steps>128) return false;
    float3 previous=a; float2 gradient=ga;
    [loop] for(uint i=1;i<=steps;++i) {
        float2 xy=lerp(a.xy,b.xy,float(i)/steps);
        float z; float2 g; uint kind;
        if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,xy,z,g,kind) || !SDContactCompatible(previous,gradient,float3(xy,z),g)) return false;
        previous=float3(xy,z); gradient=g;
    }
    return true;
}

// Find the supporting face of the sampled convex hull against the local plane.
// Only physically contacting points on one continuous surface shape the imprint.
bool ResolveConvex(uint candidate,float3 origin,float4 rotation,inout float4 footprintPoint,inout float4 shape,out float3 support,out float2 gradient)
{
    support=0; gradient=0;
    float3 world[SD_CONVEX_SAMPLES], contacts[SD_CONVEX_SAMPLES];
    float2 gradients[SD_CONVEX_SAMPLES];
    uint count=min((uint)Convex[candidate].origin.w,SD_CONVEX_SAMPLES);
    [loop] for(uint i=0;i<count;++i) world[i]=origin+RotateConvex(Convex[candidate].points[i].xyz,rotation);
    uint valid=0;
    [loop] for(uint j=0;j<count;++j) {
        float3 p=world[j]; float z; float2 g; uint kind;
        if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,p.xy,z,g,kind)) continue;
        float nz=rsqrt(1+dot(g,g));
        float clearance=(p.z-z)*nz;
        if(clearance < -4 || clearance > 2) continue;
        float lowest=clearance;
        [loop] for(uint k=0;k<count;++k) lowest=min(lowest,(world[k].z-z-dot(g,world[k].xy-p.xy))*nz);
        if(clearance>lowest+2.0) continue;
        float2 xy=p.xy+clearance*nz*g;
        float expected=z+dot(g,xy-p.xy);
        float2 corrected;
        if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,xy,z,corrected,kind)||abs(z-expected)>StaticTuning.x) continue;
        contacts[valid]=float3(xy,z); gradients[valid++]=corrected;
    }
    if(valid==0) return false;
    // Prefer the largest mutually compatible support group, not the lowest
    // point of an unrelated step or an underside sharing the same XY.
    uint best=0,bestCount=0;
    [loop] for(uint a=0;a<valid;++a) {
        uint matches=0;
        [loop] for(uint b=0;b<valid;++b) if(SDContactCompatible(contacts[a],gradients[a],contacts[b],gradients[b])) ++matches;
        if(matches>bestCount) { best=a; bestCount=matches; }
    }
    uint mask=0;
    float longest=0;
    float2 forward=float2(1,0);
    [loop] for(uint n=0;n<valid;++n) if(ConvexSurfacePath(contacts[best],gradients[best],contacts[n],gradients[n])) mask|=1u<<n;
    if(mask==0) return false;
    [loop] for(uint a=0;a<valid;++a) if((mask&(1u<<a))!=0) {
        [loop] for(uint b=a+1;b<valid;++b) if((mask&(1u<<b))!=0) {
            float2 delta=contacts[b].xy-contacts[a].xy;
            float len=dot(delta,delta);
            if(len>longest) { longest=len; forward=delta*rsqrt(len); }
        }
    }
    float2 right=float2(-forward.y,forward.x);
    float2 low=1e20,high=-1e20;
    [loop] for(uint n=0;n<valid;++n) if((mask&(1u<<n))!=0) {
        float2 delta=contacts[n].xy-contacts[best].xy;
        float2 xy=float2(dot(delta,forward),dot(delta,right));
        low=min(low,xy); high=max(high,xy);
    }
    float2 centre=(low+high)*0.5;
    float2 xy=contacts[best].xy+forward*centre.x+right*centre.y;
    float z; uint kind;
    if(!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,xy,z,gradient,kind)||!ConvexSurfacePath(contacts[best],gradients[best],float3(xy,z),gradient)) return false;
    support=float3(xy,z);
    // A point/edge contact still needs a small footprint; a supported face
    // gets its actual oriented extent rather than the full bounding radius.
    float2 halfExtent=clamp((high-low)*0.5+1.0,1.0,128.0);
    footprintPoint.w=halfExtent.x; shape.z=halfExtent.y; shape.xy=forward;
    return true;
}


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

bool StaticSnowAt(float2 xy,float3 support,float2 gradient)
{
    float z; float2 g; uint kind;
    if (!SDContactPlane(CaptureDepth,CaptureClass,SurfacePlane,xy,z,g,kind) || kind!=SD_CAPTURE_STATIC || !SDContactCompatible(support,gradient,float3(xy,z),g)) return false;
    uint2 dims; CaptureDepth.GetDimensions(dims.x,dims.y);
    float2 texel;
    if(!SDProjectPixel(float3(xy,z)-StaticEye.xyz,StaticCaptureToClip,dims,texel)) return false;
    return Raise.Load(int3(int2(round(texel)),0))>1e-3;
}
bool FootprintHasStaticSnow(float4 footprintPoint,float4 shape,float2 gradient)
{
    if(StaticSnowAt(footprintPoint.xy,footprintPoint.xyz,gradient)) return true;
    float2 f=shape.z>0 && dot(shape.xy,shape.xy)>1e-6?normalize(shape.xy):float2(1,0);
    float2 side=float2(-f.y,f.x);
    [unroll] for(uint j=0;j<8;++j) {
        float angle=j*0.7853981634;
        float2 xy=footprintPoint.xy+0.8*(f*cos(angle)*footprintPoint.w+side*sin(angle)*(shape.z>0?shape.z:footprintPoint.w));
        if(StaticSnowAt(xy,footprintPoint.xyz,gradient)) return true;
    }
    return false;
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
    if(id.y!=0 || i>=SD_MAX_CANDIDATES) return;
    Contacts[uint2(i,0)]=0;
    Contacts[uint2(i,1)]=0;
    Contacts[uint2(i,2)]=0;
    Contacts[uint2(i,3)]=0;
    Contacts[uint2(i,4)]=0;
    if(i>=(uint)StampControl.x || StampMetadata[i].z<0.5) return;
    float4 footprintPoint=StampPoints[i], shape=StampShapes[i];
    float3 support=0;
    float2 gradient=0;
    float2 motion=0;
    float radius=StampCapsuleA[i].w;
    bool convex=Convex[i].origin.w>0;
    if(convex) {
        if(!ResolveConvex(i,Convex[i].origin.xyz,Convex[i].rotation,footprintPoint,shape,support,gradient)) return;
    } else if(radius>0) {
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
    if(!FootprintHasStaticSnow(footprintPoint,shape,gradient)) return;
    Contacts[uint2(i,0)]=footprintPoint;
    Contacts[uint2(i,1)]=shape;
    Contacts[uint2(i,2)]=float4(StampRims[i].x,gradient,1);
    float4 bounds=ContactBounds(footprintPoint,shape,motion);
    uint samples=0;
    if(convex && Convex[i].previousOrigin.w>0) {
        float3 a=Convex[i].origin.xyz,b=Convex[i].previousOrigin.xyz;
        float4 qa=Convex[i].rotation,qb=Convex[i].previousRotation;
        float extent=0;
        [loop] for(uint n=0;n<min((uint)Convex[i].origin.w,SD_CONVEX_SAMPLES);++n) extent=max(extent,length(Convex[i].points[n].xyz));
        float angle=2*acos(saturate(abs(dot(qa,qb))));
        uint steps=max(1u,(uint)ceil((length(b-a)+extent*angle)/max(0.25,min(2.0,extent*0.25))));
        if(steps<=SD_ROTATION_SAMPLES) {
            float3 lastSupport=support; float2 lastGradient=gradient;
            float4 sweepBounds=bounds; bool valid=true;
            [loop] for(uint j=1;j<=steps;++j) {
                float t=float(j)/steps;
                float4 posePoint=StampPoints[i],poseShape=StampShapes[i];
                float3 poseSupport; float2 poseGradient;
                if(!ResolveConvex(i,lerp(a,b,t),InterpolateRotation(qa,qb,t),posePoint,poseShape,poseSupport,poseGradient) ||
                   !ConvexSurfacePath(lastSupport,lastGradient,poseSupport,poseGradient) || length(poseSupport-lastSupport)>max(4.0,extent)) { valid=false; break; }
                posePoint.xyz=poseSupport;
                uint row=SD_ROTATION_FIRST_ROW+(j-1)*3;
                Contacts[uint2(i,row)]=posePoint;
                Contacts[uint2(i,row+1)]=poseShape;
                Contacts[uint2(i,row+2)]=float4(StampRims[i].x,poseGradient,1);
                float4 poseBounds=ContactBounds(posePoint,poseShape,0);
                sweepBounds=float4(min(sweepBounds.xy,poseBounds.xy),max(sweepBounds.zw,poseBounds.zw));
                lastSupport=poseSupport; lastGradient=poseGradient;
            }
            if(valid) { samples=steps; bounds=sweepBounds; }
        }
    } else if(radius>0 && StampMotion[i].w==2.0) {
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
