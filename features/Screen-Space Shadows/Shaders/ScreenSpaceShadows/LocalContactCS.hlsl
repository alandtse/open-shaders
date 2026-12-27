// Short contact shadows for local lights such as candles, campfires and forges. The trace casts one short ray per quarter-resolution
// texel toward one of the lights that reach it. BLUR, the second pass, smooths the ray pattern into soft edges at
// half resolution. There is no history, so the result is stable and only depends on the current frame's depth.
// VR packs both eyes side by side: UVs are eye-local, texels and pixels are packed. Rays that leave one eye's image go on
// in the other's, and STEREO_SYNC, a third pass, makes the eyes agree on the surfaces both see.
// Output (R16G16_FLOAT): r = occlusion of the lights flagged ContactShadow (-1 = none reaches the surface),
// g = linear view depth, clamped to 60000 (half-float range).
// The sun is covered by Bend (RaymarchCS).

#include "Common/FrameBuffer.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/VR.hlsli"
#include "Common/VRReproject.hlsli"
#include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"

#if defined(BLUR)
Texture2D<float2> TraceTexture : register(t1);
#elif defined(STEREO_SYNC)
Texture2D<float2> ContactTexture : register(t1);  // BLUR's result
#endif

#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t0);
#else
Texture2D<SCENE_DEPTH_FORMAT> DepthTexture : register(t0);
#endif
RWTexture2D<float2> Output : register(u0);

#define CONTACT_DEPTH(pixel) DepthTexture.Load(int3(pixel, 0))
#include "ScreenSpaceShadows/LocalContactTrace.hlsli"

#define MAX_CONTACT_LIGHTS 64  // Mirrors ScreenSpaceShadows::MAX_CONTACT_LIGHTS

struct ContactLight
{
	float3 Position;  // Relative to the first eye
	float InvRange;   // Shadows reach part of the light's radius
	float Intensity;
	float Strength;  // Fades out with distance when there are too many lights
	float Radius;
	float pad;
};

cbuffer LocalContactCB : register(b1)
{
	float2 OutputSize;  // Dispatched extent: half the render size
	float Strength;
	uint LightCount;
	ContactLight Lights[MAX_CONTACT_LIGHTS];
};

// Extent of the trace result. Its texel (x, y) lies on half-resolution texel (2x, 2y).
float2 TraceSize()
{
	return ceil(OutputSize * 0.5);
}

#if !defined(BLUR) && !defined(STEREO_SYNC)

// Eye-relative position and normal. Neighbours differ from the centre only in NDC x/y and depth, so their
// homogeneous positions are the centre's plus columns of the inverse view-projection.
float3 ReconstructPosition(int2 pixel, uint eye, float depth, out float4 center)
{
	float2 uv = (float2(pixel - LocalContact::EyeOrigin(eye)) + 0.5) / LocalContact::RenderSize();
	center = mul(FrameBuffer::CameraViewProjInverse[eye], float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
	return center.xyz / center.w;
}

float3 ReconstructNormal(int2 pixel, uint eye, float depth, float4 center, float3 position)
{
	const float4x4 m = FrameBuffer::CameraViewProjInverse[eye];
	float4 columnX = float4(m[0][0], m[1][0], m[2][0], m[3][0]) * (2.0 / LocalContact::RenderSize().x);
	float4 columnY = float4(m[0][1], m[1][1], m[2][1], m[3][1]) * (-2.0 / LocalContact::RenderSize().y);
	float4 columnZ = float4(m[0][2], m[1][2], m[2][2], m[3][2]);
	// Per axis, the neighbour closer in depth lies on the same surface.
	float4 delta = float4(DepthTexture.Load(int3(pixel + int2(1, 0), 0)), DepthTexture.Load(int3(pixel - int2(1, 0), 0)),
					   DepthTexture.Load(int3(pixel + int2(0, 1), 0)), DepthTexture.Load(int3(pixel - int2(0, 1), 0))) -
	               depth;
	float2 side = float2(abs(delta.x) < abs(delta.y) ? 1.0 : -1.0, abs(delta.z) < abs(delta.w) ? 1.0 : -1.0);
	// A neighbour outside the eye's image is unrendered or the other eye's.
	const int2 eyePixel = pixel - LocalContact::EyeOrigin(eye);
	side = eyePixel < 1 ? 1.0 : (eyePixel + 1 >= int2(LocalContact::RenderSize()) ? -1.0 : side);
	float4 h = center + columnX * side.x + columnZ * (side.x > 0.0 ? delta.x : delta.y);
	float4 v = center + columnY * side.y + columnZ * (side.y > 0.0 ? delta.z : delta.w);
	float3 normal = normalize(cross((h.xyz / h.w - position) * side.x, (v.xyz / v.w - position) * side.y));
	return dot(normal, position) > 0.0 ? -normal : normal;  // face the camera
}

groupshared int3 TileMin;  // Bounds of the group's surface positions
groupshared int3 TileMax;
groupshared uint TileLights[2];  // Bit per light that reaches the bounds

// How much light i adds to a surface, which decides its share of the rays.
float GetWeight(uint i, float3 position, float3 normal, out float falloff)
{
	float3 toLight = (Lights[i].Position - position) * Lights[i].InvRange;
	falloff = saturate(1.0 - dot(toLight, toLight));
	// Weighted by angle, as the lighting is: a flickering candle nearly level with a surface lights it little, and
	// must not switch shadows on and off across it. The margin leaves no lit gaps on the facets of a curved surface.
	float facing = saturate(dot(normal, toLight) / max(length(toLight), 1e-4) + 0.1);
	return Lights[i].Intensity * Lights[i].Strength * falloff * falloff * facing;
}

// The group has a thread per light: MAX_CONTACT_LIGHTS = 8 * 8.
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	if (index == 0) {
		TileMin = 2147483647;
		TileMax = -2147483647;
		TileLights[0] = 0;
		TileLights[1] = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	int2 pixel = int2(id * 4);
	uint eye = LocalContact::EyeFromPixel(pixel);
	float depth = DepthTexture.Load(int3(pixel, 0));
	float viewZ = SharedData::GetScreenDepth(depth);
	bool inside = all(float2(id) < TraceSize());
	bool traced = inside && viewZ >= LocalContact::MIN_SURFACE_DEPTH && viewZ < LocalContact::MAX_DISTANCE;
	float4 center = 0.0;
	float3 position = 0.0;
	[branch] if (traced)
	{
		position = ReconstructPosition(pixel, eye, depth, center) + LocalContact::EyeOffset(eye);
		int3 low = int3(floor(position));
		InterlockedMin(TileMin.x, low.x);
		InterlockedMin(TileMin.y, low.y);
		InterlockedMin(TileMin.z, low.z);
		InterlockedMax(TileMax.x, low.x + 1);
		InterlockedMax(TileMax.y, low.y + 1);
		InterlockedMax(TileMax.z, low.z + 1);
	}
	GroupMemoryBarrierWithGroupSync();

	if (index < LightCount && TileMin.x <= TileMax.x) {
		float3 toBounds = (clamp(Lights[index].Position, float3(TileMin), float3(TileMax)) - Lights[index].Position) * Lights[index].InvRange;
		if (dot(toBounds, toBounds) < 1.0)
			InterlockedOr(TileLights[index / 32], 1u << (index % 32));
	}
	GroupMemoryBarrierWithGroupSync();

	if (!inside)
		return;
	float2 result = float2(0.0, min(viewZ, 60000.0));  // half-float range
	[branch] if (traced && (TileLights[0] | TileLights[1]))
	{
		float3 normal = ReconstructNormal(pixel, eye, depth, center, position - LocalContact::EyeOffset(eye));
		// 16 combinations of light, step offset and target on the light, one per texel of a 4x4 block, which BLUR cancels
		// out. Fixed to the screen, so nothing flickers, and in step between the eyes.
		uint2 b = (id - uint2(ScreenSpaceShadows::ClampToEyeTexels(0, eye, 4, int2(TraceSize())))) & 3u;
		uint pattern = 4u * (((b.x ^ b.y) & 1u) * 2u + (b.y & 1u)) + ((b.x ^ b.y) >> 1) * 2u + (b.y >> 1);
		// Each light the surface faces gets a share of the block's rays that matches its share of the light. Two
		// flickering lights then blend; tracing only the stronger one would make shadows jump as they trade places.
		// One ray per texel keeps the cost the same for any number of lights.
		bool inRange = false;
		float total = 0.0;
		float falloff = 0.0;
		uint word;
		[unroll] for (word = 0; word < 2; word++)
		{
			[loop] for (uint bits = TileLights[word]; bits; bits &= bits - 1)
			{
				total += GetWeight(word * 32 + firstbitlow(bits), position, normal, falloff);
				inRange = inRange || falloff > 0.0;
			}
		}
		[branch] if (total > 0.0)
		{
			float pick = (((pattern * 11u + 5u) & 15u) + 0.5) / 16.0 * total;
			uint picked = 0;
			[unroll] for (word = 0; word < 2; word++)
			{
				[loop] for (uint bits = TileLights[word]; bits && pick >= 0.0; bits &= bits - 1)
				{
					uint i = word * 32 + firstbitlow(bits);
					float weight = GetWeight(i, position, normal, falloff);
					picked = weight > 0.0 ? i : picked;
					pick -= weight;
				}
			}
			ContactLight light = Lights[picked];
			float3 toLight = light.Position - position;
			falloff = saturate(1.0 - dot(toLight, toLight) * light.InvRange * light.InvRange);
			toLight = normalize(toLight);
			float fade = LocalContact::GetDistanceFade(viewZ) * saturate(4.0 * falloff);
			const float reach = LocalContact::GetReach(light.Radius);
			float stepOffset = (((pattern * 7u + 3u) & 15u) + 0.5) / 16.0;
			float3 tangent = normalize(cross(toLight, abs(toLight.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0)));
			float2 disk;
			sincos(pattern * 2.399963, disk.y, disk.x);          // golden angle
			disk *= sqrt((pattern + 0.5) / 16.0) * reach / 6.0;  // bigger fires cast softer shadows
			float3 target = light.Position + tangent * disk.x + cross(toLight, tangent) * disk.y;
			float3 origin = position + normal * LocalContact::GetOriginOffset(viewZ);
			result.x = LocalContact::Trace(origin, target, reach, stepOffset, eye) * fade * light.Strength * Strength;
		}
		else if (inRange)
		{
			// Facing away from every light: no estimate, so the upsample skips the texel. Counted as unoccluded it would
			// leave a lit rim on the shadowed floor around an object.
			result.x = -1.0;
		}
	}
	Output[id] = result;
}
#elif defined(BLUR)
// Smooths with a tent reaching 8 texels to each side. That is a 4x4 average of trace texels applied twice: it cancels
// the ray pattern and, unlike a single average, leaves no visible blocks. Only texels at a similar depth count.
groupshared float2 Texels[12 * 12];  // Trace texels the group's tents cover
groupshared uint AnyShadow;

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID, uint2 group : SV_GroupID, uint2 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	if (index == 0)
		AnyShadow = 0;
	GroupMemoryBarrierWithGroupSync();

	int2 first = int2(group * 4) - 3;
	int2 last = int2(TraceSize()) - 1;
	[unroll] for (uint slot = index; slot < 12 * 12; slot += 64)
	{
		Texels[slot] = TraceTexture[clamp(first + int2(slot % 12, slot / 12), 0, last)];
		if (Texels[slot].x > 0.0)
			InterlockedOr(AnyShadow, 1);
	}
	GroupMemoryBarrierWithGroupSync();

	if (any(float2(id) >= OutputSize))
		return;
	float viewZ = min(SharedData::GetScreenDepth(DepthTexture.Load(int3(id * 2, 0))), 60000.0);  // half-float range
	float2 result = float2(0.0, viewZ);
	[branch] if (AnyShadow && viewZ < LocalContact::MAX_DISTANCE)
	{
		float tolerance = 1.0 / (0.05 * viewZ + 0.5);
		// The 8x8 trace texels start 6 (even texels) or 7 (odd texels) to the left and above.
		uint2 corner = local / 2;
#	if defined(VR)
		const uint eye = LocalContact::EyeFromPixel(int2(id * 2));
		const int rightEyeStart = ScreenSpaceShadows::ClampToEyeTexels(0, 1, 4, int2(TraceSize())).x;
#	endif
		float2 start = -6.0 - float2(local & 1);
		float4 leftWeights = saturate(1.0 - abs(start.x + float4(0.0, 2.0, 4.0, 6.0)) / 8.0);
		float4 rightWeights = saturate(1.0 - abs(start.x + float4(8.0, 10.0, 12.0, 14.0)) / 8.0);
		float sum = 0.0;
		float weight = 0.0;
		[unroll] for (uint i = 0; i < 16; i++)
		{
			uint row = i / 2;
			uint slot = (corner.y + row) * 12 + corner.x + (i % 2) * 4;
			float4x2 texels = float4x2(Texels[slot], Texels[slot + 1], Texels[slot + 2], Texels[slot + 3]);
			float4 occlusion = texels._m00_m10_m20_m30;
			float4 w = saturate(1.0 - abs(start.y + 2.0 * row) / 8.0) * ((i % 2) ? rightWeights : leftWeights);
			w *= saturate(1.0 - abs(texels._m01_m11_m21_m31 - viewZ) * tolerance) * (occlusion >= 0.0);
#	if defined(VR)
			w *= (first.x + int(corner.x + (i % 2) * 4) + int4(0, 1, 2, 3) >= rightEyeStart) == (eye == 1);
#	endif
			sum += dot(occlusion, w);
			weight += dot(w, 1.0);
		}
		// The minimum weight fades lone texels, whose estimate comes from a bad normal on an edge.
		result.x = weight > 0.0 ? sum / max(weight, 2.0) : -1.0;
	}
	Output[id] = result;
}
#else
// Gives a surface both eyes see the darker of their results, as the sun's StereoSyncCS does: an occluder may be hidden
// from one eye or outside its image.
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= OutputSize))
		return;
	float2 result = ContactTexture[id];
	[branch] if (result.x >= 0.0 && result.y >= LocalContact::MIN_SURFACE_DEPTH && result.y < LocalContact::MAX_DISTANCE)
	{
		const int2 pixel = int2(id * 2);
		const uint eye = LocalContact::EyeFromPixel(pixel);
		const uint otherEye = 1 - eye;
		const float2 uv = (float2(pixel - LocalContact::EyeOrigin(eye)) + 0.5) / LocalContact::RenderSize();
		const float3 otherUV = Stereo::ConvertMonoUVToOtherEye(float3(uv, DepthTexture.Load(int3(pixel, 0))), eye);
		[branch] if (all(otherUV.xy == saturate(otherUV.xy)))
		{
			// A texel's depth is its first pixel's, half a pixel before the centre the lookup assumes.
			const float2 otherPosition = otherUV.xy * LocalContact::RenderSize() + LocalContact::EyeOrigin(otherEye) + 0.5;
			const float2 other = ScreenSpaceShadows::SampleLocalContact(ContactTexture, otherPosition, SharedData::GetScreenDepth(otherUV.z), otherEye, int2(OutputSize));
			result.x = lerp(result.x, max(result.x, other.x), saturate(other.y) * Stereo::IsOutsideFrameFade(otherUV.xy));
		}
	}
	Output[id] = result;
}
#endif
