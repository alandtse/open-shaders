#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"
#include "ScreenSpacePhysicalParticles/Flames/FlameCardMath.hlsli"

cbuffer FlameCardConstants : register(b4)
{
	uint FirstFlame;
	uint PaletteFlags;  // 1 = color, 2 = opacity
	float ColorScale;
	float SoftDepth;
	float NearFadeDistance;
	uint SceneGammaTarget;
	uint Additive;
	uint StretchFlags;
	float4 Stretch;  // aspect, aspect at full speed, and the speeds between which it changes
	float4 FogParameters;
	float4 FogNearColor;
	float4 FogFarColor;
	float3 Emittance;
	float LightingInfluence;
};

struct VertexOutput
{
	float4 Position: SV_POSITION;
	float3 RelativePosition: TEXCOORD0;
	float2 UV: TEXCOORD1;
	nointerpolation float4 Color: COLOR0;
	nointerpolation float3 FacingAndRadius: TEXCOORD2;
	nointerpolation uint Card: TEXCOORD3;
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
	nointerpolation uint EyeIndex: TEXCOORD4;
#endif
};

#if defined(VSHADER)
#	include "ScreenSpacePhysicalParticles/NativeParticles/NativeParticleBillboard.hlsli"
#	include "ScreenSpacePhysicalParticles/ProceduralQuad.hlsli"

struct Flame
{
	float3 Center;
	float Radius;
	float4 Color;
	float4 Frame;
	float2 Turn;
	float2 Facing;
	float3 Velocity;
	float Padding;
};
StructuredBuffer<Flame> Flames : register(t0);

static const uint QUAD_VERTICES = 6;
static const uint QUAD_CORNERS[QUAD_VERTICES] = { 0, 1, 2, 2, 1, 3 };
static const uint LEVEL_CARD = 2;

VertexOutput VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VertexOutput output = (VertexOutput)0;
	uint localIndex, eye;
	SSPPUnpackInstance(instanceID, localIndex, eye);
	const Flame flame = Flames[FirstFlame + localIndex];
	output.Card = vertexID / QUAD_VERTICES;
	const float2 corner = GetProceduralQuadCorner(QUAD_CORNERS[vertexID % QUAD_VERTICES]);
	const float3 along = float3(flame.Facing, 0.0f);
	const float3 across = float3(-flame.Facing.y, flame.Facing.x, 0.0f);
	const float3 right = output.Card == 1u ? across : along;
	const float3 up = output.Card == LEVEL_CARD ? across : float3(0.0f, 0.0f, 1.0f);
	const float2 cardVelocity = float2(dot(flame.Velocity, right), dot(flame.Velocity, up));
	const float2 place = flame.Radius * (StretchFlags != 0u ?
												NativeBillboardOffset(corner, cardVelocity, 0.0f, StretchFlags, Stretch.xy, Stretch.zw) :
												FlameCards::TurnCorner(corner, flame.Turn));
	output.RelativePosition = flame.Center - FrameBuffer::CameraPosAdjust[eye].xyz + right * place.x + up * place.y;
	output.UV = FlameCards::PictureUV(corner, flame.Frame);
	output.Color = flame.Color;
	output.FacingAndRadius = float3(flame.Facing, flame.Radius);
	const Stereo::VR_OUTPUT stereo = SSPPStereoVSOutput(mul(FrameBuffer::CameraViewProj[eye], float4(output.RelativePosition, 1)), eye);
	output.Position = stereo.VRPosition;
#	if defined(VR)
	output.EyeIndex = eye;
	output.ClipDistance = stereo.ClipDistance;
	output.CullDistance = stereo.CullDistance;
#	endif
	return output;
}
#endif

#if defined(PSHADER)
Texture2D<float4> Picture : register(t0);
Texture2D<float4> Palette : register(t1);
Texture2D<float> SceneDepth : register(t2);
SamplerState LinearSampler : register(s0);

#	define SCENE_SUNLIGHT_SAMPLER LinearSampler
#	include "Common/SceneSunlight.hlsli"

#	include "Common/EffectContrast.hlsli"
#	include "Common/EffectSceneLight.hlsli"
#	include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"
#	include "ScreenSpacePhysicalParticles/SceneFog.hlsli"

static const float FLAME_INVISIBLE_SHARE = 0.01f;
// Depth, in flame radii, over which a card fades into the surface it cuts through.
static const float FLAME_CONTACT_RADII = 0.2f;
// Farthest distance to the eye, in flame radii, at which a card starts to fade; keeps small torch flames whole at arm's length.
static const float FLAME_NEAR_FADE_RADII = 2.0f;

/** @brief Outdoor light on a flame that covers what is behind it, as Effect.hlsl gives it to the game's sprites: brighter by day, and never darker than its own glow. */
float3 SceneLitFlame(float3 authored, float3 worldPosition, uint eye)
{
	const float intensity = SSPPColor::ParticleEffectMult();
	const float3 emittance = Color::CompensateGammaInput(Emittance, Color::GameGamma) * intensity;
	const bool useAmbient = EffectSceneLight::UsesAmbient();
	float3 result;
	[branch] if (LightingInfluence <= 0.0f || (!useAmbient && (!ENABLE_LL || SharedData::InInterior)))
	{
		result = EffectSceneLight::Tint(authored, emittance, LightingInfluence);
	}
	else
	{
		const float3 cameraPosition = FrameBuffer::CameraPosAdjust[eye].xyz;
		const float3 sunlight = EffectSceneLight::GetSunlightTransmission(ShadowSampling::GetWorldShadow(worldPosition, cameraPosition, eye), worldPosition, cameraPosition, LinearSampler);
		const float3 lit = EffectSceneLight::Shade(useAmbient ? authored : authored * emittance, 0.0f, EffectSceneLight::GetSunColor(useAmbient), ShadowSampling::GetAmbientLighting(worldPosition), sunlight, useAmbient, false, true);
		const float unlitIntensity = useAmbient ? intensity : 1.0f;
		const float3 glow = lerp(authored * unlitIntensity, authored * emittance, LightingInfluence) * EffectSceneLight::GetSelfLitAmount(authored);
		result = max(lerp(authored, lit, LightingInfluence) * unlitIntensity, glow);
	}
	return result;
}

// Premultiplied: every card is laid over the scene once per eye.
float4 PSMain(VertexOutput input) :
	SV_TARGET
{
	uint eye = 0u;
#	if defined(VR)
	eye = input.EyeIndex;
#	endif
	const float3 toPixel = input.RelativePosition - FrameBuffer::ViewToWorld(0.0f.xxx, true, eye);
	const float eyeDistance = max(length(toPixel), EPSILON_DIVISION);
	const float3 direction = toPixel / eyeDistance;
	const float2 facing = input.FacingAndRadius.xy;
	const float share = FlameCards::CardShares(float3(dot(direction.xy, float2(-facing.y, facing.x)), dot(direction.xy, facing), direction.z))[input.Card];
	const float clearance = SharedData::GetScreenDepth(SceneDepth.Load(int3(input.Position.xy, 0))) - SharedData::GetScreenDepth(input.Position.z);
	clip(min(share - FLAME_INVISIBLE_SHARE, clearance));

	const float4 texel = Picture.Sample(LinearSampler, input.UV);
	const float3 authored = (PaletteFlags & 1u) != 0u ? Palette.SampleLevel(LinearSampler, float2(texel.g, input.Color.r), 0).rgb : texel.rgb * input.Color.rgb;
	float opacity = (PaletteFlags & 2u) != 0u ? Palette.SampleLevel(LinearSampler, float2(texel.a, input.Color.a), 0).a : texel.a * input.Color.a;
	const float radius = input.FacingAndRadius.z;
	const float nearFade = min(NearFadeDistance, FLAME_NEAR_FADE_RADII * radius);
	opacity *= saturate(clearance / max(SoftDepth, FLAME_CONTACT_RADII * radius)) * saturate(eyeDistance / max(nearFade, EPSILON_DIVISION));
	const float alpha = FlameCards::CardOpacity(opacity, share, Additive != 0u);
	clip(alpha - EPSILON_VISIBLE_ALPHA);

	const float fog = SSPPSceneFog::Amount(eyeDistance, FogParameters);
	float3 light = Color::CompensateGammaInput(authored * ColorScale, Color::GameGamma);
	[branch] if (Additive != 0u)
	{
		[branch] if (EffectContrast::UsesPhysicalSky())
			light *= EffectContrast::PhysicalSkyScale();
		light = Color::EffectLight(SSPPColor::AdditiveEffect(light * (1.0f - fog), true));
	}
	else light = SSPPSceneFog::Apply(Color::EffectLight(SceneLitFlame(light, input.RelativePosition, eye)), fog, FogNearColor.rgb, FogFarColor.rgb);
	return float4(SSPPColor::ToSceneTarget(light, SceneGammaTarget) * alpha, Additive != 0u ? 0.0f : alpha);
}
#endif
