#include "SnowDeformation/StaticContact.hlsli"
Texture2D<float4> Contacts : register(t0);
RWTexture2D<uint> Selection : register(u0);
// Deterministic selection in existing gathering order. One logical candidate can
// update both fields; only accepted candidates count towards either limit.
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    if(any(id!=0)) return;
    uint accepted=0;
    uint owners[96];
    uint count=min((uint)StampControl.x,SD_MAX_CANDIDATES);
    [loop] for(uint i=0;i<SD_MAX_CANDIDATES;++i) {
        uint mask=0;
        if(i<count && accepted<96) {
            float4 m=StampMetadata[i];
            mask=(m.y>0.5?1u:0u)|(m.z>0.5 && Contacts.Load(int3(i,2,0)).w>0.5?2u:0u);
            uint owner=asuint(m.x), own=0;
            if(mask!=0 && owner!=0) {
                [loop] for(uint j=0;j<accepted;++j) if(owners[j]==owner) ++own;
                if(own>=12) mask=0;
            }
            if(mask!=0) owners[accepted++]=owner;
        }
        Selection[uint2(i,0)]=mask;
    }
}
