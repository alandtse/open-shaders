#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"
#include "ScreenSpacePhysicalParticles/NativeParticles/NativeParticleAtlas.hlsli"
#include "ScreenSpacePhysicalParticles/NativeParticles/NativeParticleBillboard.hlsli"
#include "ScreenSpacePhysicalParticles/NativeParticles/NativeParticleLimits.hlsli"
#include "ScreenSpacePhysicalParticles/ProceduralQuad.hlsli"

cbuffer NativeMaterial : register(b4)
{
	uint MaterialIndex, MaterialReserved0, MaterialReserved1, AlphaBlend;
	float4 BaseColor;
	float4 Color0, Color1, Color2;
	float FadeIn, FadeOut, Color1End, Color2Start;
	float Color2End, Color3Start;
	uint HasColor, ScaleCount;
	float AlphaThreshold, MaximumScale;
	uint AtlasCount, SourceOne;
	float4 Scale[32];
	float4 Atlas[SSPP_NATIVE_ATLAS_FRAME_LIMIT];
	uint EffectFlags;
	float SoftDepth, ColorScale, MaterialPadding;
	uint AnimateAtlas, AtlasEndFrame;
	float AtlasLoopStart, AtlasLoopFudge;
	float AspectRatio;
	uint BillboardFlags;
	float SpeedAspect, SpeedStart;
	float SpeedEnd;
	uint ClampMode;
	float LightingInfluence;
	uint AspectPadding;
	float4 FalloffData;
};

static const float NATIVE_ALPHA_CLIP = 0.003f;

cbuffer NativeFrame : register(b7)
{
	uint ParticleCapacity, DebugQuads;
	uint SceneGammaTarget, FrameReserved;
	float4 FogParameters, FogNearColor, FogFarColor;
};

struct VertexOutput
{
	float4 Position: SV_POSITION;
	float2 UV: TEXCOORD0;
	nointerpolation float4 Color: TEXCOORD1;
	float Falloff: TEXCOORD2;
	float3 RelativePosition: TEXCOORD3;
	nointerpolation float3 PointLights: TEXCOORD7;
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
	nointerpolation uint EyeIndex: TEXCOORD4;
#endif
};

#ifdef VSHADER
StructuredBuffer<float4> PositionAge : register(t0);
StructuredBuffer<float4> VelocityLifetime : register(t1);
StructuredBuffer<float4> Appearance : register(t2);
StructuredBuffer<uint> VisibleIDs : register(t5);
StructuredBuffer<SSPPParticleAuxState> Auxiliary : register(t6);
StructuredBuffer<uint> MaterialBins : register(t7);
StructuredBuffer<float4> PointLightBuffer : register(t8);

float4 NativeColor(float t)
{
	float4 color = Color1;
	if (Color2Start > Color1End && t < Color2Start)
		color.rgb = lerp(Color0.rgb, Color1.rgb, saturate((t - Color1End) / (Color2Start - Color1End)));
	else if (Color3Start > Color2End && t > Color2End)
		color.rgb = lerp(Color1.rgb, Color2.rgb, saturate((t - Color2End) / (Color3Start - Color2End)));
	if (FadeOut > 0 && FadeOut < 1 && t > FadeOut)
		color.a = lerp(Color1.a, Color2.a, (t - FadeOut) / (1 - FadeOut));
	else if (FadeIn > 0 && t < FadeIn)
		color.a = lerp(Color0.a, Color1.a, t / FadeIn);
	return color;
}

VertexOutput VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VertexOutput output = (VertexOutput)0;
	uint localIndex, eye;
	SSPPUnpackInstance(instanceID, localIndex, eye);
	// StartInstanceLocation offsets instance vertex streams, not this structured-buffer lookup.
	uint id = VisibleIDs[MaterialBins[SSPP_NATIVE_MATERIAL_LIMIT + MaterialIndex] + localIndex];
	if (id >= ParticleCapacity)
		return output;
	output.PointLights = PointLightBuffer[id].xyz;
	float4 position = PositionAge[id];
	float4 appearance = Appearance[id];
	float4 velocity = VelocityLifetime[id];
	float t = saturate(position.w / max(velocity.w, EPSILON_LIFETIME));
	float radius = appearance.x;
	if (ScaleCount > 0) {
		float location = t * (ScaleCount - 1);
		uint a = (uint)location, b = min(a + 1, ScaleCount - 1);
		radius *= lerp(Scale[a / 4][a % 4], Scale[b / 4][b % 4], frac(location));
	}
	float2 corner = GetProceduralQuadCorner(vertexID);
#	if defined(VR)
	// Both eyes share one card orientation; turning it per eye would give them mismatched images.
	float3 viewer = 0.5 * (FrameBuffer::CameraPosAdjust[0].xyz + FrameBuffer::CameraPosAdjust[1].xyz);
	float3 quadRight = NativeUprightRight(position.xyz - viewer, mul(FrameBuffer::CameraViewInverse[0], float4(1, 0, 0, 0)).xyz);
	float3 quadUp = float3(0, 0, 1);
#	else
	float3 quadRight = mul(FrameBuffer::CameraViewInverse[eye], float4(1, 0, 0, 0)).xyz;
	float3 quadUp = mul(FrameBuffer::CameraViewInverse[eye], float4(0, 1, 0, 0)).xyz;
#	endif
	float2 cardVelocity = float2(dot(velocity.xyz, quadRight), dot(velocity.xyz, quadUp));
	float2 rotated = NativeBillboardOffset(corner, cardVelocity,
		appearance.y + position.w * appearance.z, BillboardFlags,
		float2(AspectRatio, SpeedAspect), float2(SpeedStart, SpeedEnd));
	float3 offset = (rotated.x * quadRight + rotated.y * quadUp) * radius;
	float3 relative = position.xyz - FrameBuffer::CameraPosAdjust[eye].xyz;
	output.RelativePosition = relative + offset;
	output.Position = mul(FrameBuffer::CameraViewProj[eye], float4(relative + offset, 1));
	output.Falloff = 1;
	if ((EffectFlags & 16) != 0) {
		float3 viewPosition = mul(FrameBuffer::CameraView[eye], float4(relative + offset, 1)).xyz;
		float cosine = abs(viewPosition.z) * rsqrt(max(dot(viewPosition, viewPosition), EPSILON_LENGTH_SQ_INVERSE));
		float interval = FalloffData.y - FalloffData.x;
		float fade = interval != 0 ? saturate((cosine - FalloffData.x) / interval) : step(FalloffData.x, cosine);
		output.Falloff = lerp(FalloffData.z, FalloffData.w, fade * fade * (3 - 2 * fade));
	}
	SSPPParticleAuxState auxiliary = Auxiliary[id];
	uint payload = auxiliary.FeaturePayloadID;
	uint atlas = min(NativeAtlasFrame(AnimateAtlas, AtlasEndFrame, payload, auxiliary.Flags, t), AtlasCount - 1);
	float4 rect = Atlas[atlas];
	output.UV = rect.xz + (corner * 0.5 + 0.5) * rect.yw;
	uint rgb = (uint)appearance.w;
	output.Color = HasColor != 0 ? NativeColor(t) : float4(float3(rgb & 255, (rgb >> 8) & 255, (rgb >> 16) & 255) / 255.0, ((payload >> 8) & 255) / 255.0);
	if ((EffectFlags & 8) != 0)
		output.Color = 1;
	Stereo::VR_OUTPUT stereo = SSPPStereoVSOutput(output.Position, eye);
	output.Position = stereo.VRPosition;
#	if defined(VR)
	output.EyeIndex = eye;
	output.ClipDistance = stereo.ClipDistance;
	output.CullDistance = stereo.CullDistance;
#	endif
	return output;
}
#endif

#ifdef PSHADER
Texture2D<float4> SourceTexture : register(t0);
Texture2D<float4> PaletteTexture : register(t1);
Texture2D<float> SceneDepth : register(t2);
SamplerState SourceSampler : register(s0);
SamplerState PaletteSampler : register(s1);
#	ifdef EXP_HEIGHT_FOG
#		define SampColorSampler PaletteSampler
#		pragma warning(push)
#		pragma warning(disable: 4000)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		pragma warning(pop)
#		undef SampColorSampler
#	endif

float4 PSMain(VertexOutput input) :
	SV_TARGET
{
	uint eye = 0u;
#	if defined(VR)
	eye = input.EyeIndex;
#	endif
	if (DebugQuads != 0)
		return float4(1, 1, 1, 1);
	float4 texel = SourceTexture.Sample(SourceSampler, input.UV);
	const bool paletteColor = (EffectFlags & 1) != 0;
	float3 tint = paletteColor ? input.Color.rgb * BaseColor.rgb :
	                             ColorManagement::SRGBToWorking(input.Color.rgb) * ColorManagement::SRGBToWorking(BaseColor.rgb) * ColorScale;
	float4 color = float4((paletteColor ? texel.rgb : Color::TextureToWorking(texel.rgb)) * tint,
		((EffectFlags & 2) != 0 ? 1 : texel.a) * input.Color.a * BaseColor.a * input.Falloff);
	if ((EffectFlags & 4) != 0) {
		float depth = SceneDepth.Load(int3(input.Position.xy, 0));
		color.a *= saturate((SharedData::GetScreenDepth(depth) - SharedData::GetScreenDepth(input.Position.z)) / SoftDepth);
		clip(color.a - NATIVE_ALPHA_CLIP);
	}
	if ((EffectFlags & 2) != 0)
		color.a = PaletteTexture.Sample(PaletteSampler, float2(texel.a, color.a)).a;
	if (paletteColor)
		color.rgb = ColorScale * Color::TextureToWorking(PaletteTexture.Sample(PaletteSampler, float2(texel.g, tint.r)).rgb);
	bool isFire = AlphaBlend == 0 && ((EffectFlags & 4) != 0 ? (EffectFlags & 3) == 3 : (EffectFlags & 32) != 0);
	if (!isFire) {
		const float3 unscaledColor = color.rgb;
		color.rgb *= lerp(1.0, SSPPColor::ParticleEffectMult(), LightingInfluence);
		color.rgb += unscaledColor * input.PointLights * LightingInfluence;
	}
	if (AlphaBlend != 0)
		color.rgb = SSPPColor::EffectMult(color.rgb);
	clip(color.a - AlphaThreshold);
	if (ENABLE_LL && SourceOne == 0)
		color.a = pow(saturate(color.a), Color::GameGamma);
	float distanceToCamera = length(mul(FrameBuffer::CameraView[eye], float4(input.RelativePosition, 1)).xyz);
	float fog = min(FogParameters.w, pow(saturate(distanceToCamera * FogParameters.y - FogParameters.x), max(FogParameters.z, EPSILON_DOT_CLAMP)));
	float3 fogColor = lerp(ColorManagement::SRGBToWorking(FogNearColor.rgb), ColorManagement::SRGBToWorking(FogFarColor.rgb), fog);
	float heightFog = 0;
#	ifdef EXP_HEIGHT_FOG
	if (SharedData::exponentialHeightFogSettings.enabled) {
		float4 result = ExponentialHeightFog::GetExponentialHeightFog(input.RelativePosition,
			FrameBuffer::CameraPosAdjust[eye].xyz, fogColor,
			float4(FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(input.Position.xy), input.Position.z, 1));
		heightFog = result.w;
		if (AlphaBlend != 0)
			color.a *= 1 - heightFog;
		if (ExponentialHeightFog::ShouldDisableVanillaFog())
			fog = 0;
		color.rgb = AlphaBlend != 0 ? lerp(lerp(color.rgb, fogColor, fog), result.rgb, heightFog) : color.rgb * (1 - fog) * (1 - heightFog);
	} else
#	endif
		color.rgb = AlphaBlend != 0 ? lerp(color.rgb, fogColor, fog) : color.rgb * (1 - fog);
	if (AlphaBlend == 0)
		color.rgb = SSPPColor::AdditiveEffect(color.rgb, isFire);
	color.rgb = SSPPColor::ToSceneTarget(color.rgb, SceneGammaTarget);
	return color;
}
#endif
