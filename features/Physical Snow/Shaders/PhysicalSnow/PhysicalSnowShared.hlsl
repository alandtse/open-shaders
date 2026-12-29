#define DIRECT_LIGHTING_CONSUMER
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleMarkers.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"
#include "ScreenSpacePhysicalParticles/ProceduralQuad.hlsli"

#if defined(PSHADER)
#	include "Common/Color.hlsli"
SamplerState SnowLightingSampler : register(s0);
SamplerState SnowAtlasSampler : register(s1);
Texture2D<float4> SnowAtlas : register(t0);
static const float SSPP_SNOW_ATLAS_PEAK_ALPHA_INVERSE = 255.0f / 136.0f;
#	define LinearSampler SnowLightingSampler
#	include "Common/ShadowSampling.hlsli"
#	define SCENE_SUNLIGHT_SAMPLER SnowLightingSampler
#	include "Common/SceneSunlight.hlsli"
#	include "Common/SceneAmbient.hlsli"
#	include "ScreenSpacePhysicalParticles/ParticleLighting.hlsli"
#endif
#include "PhysicalSnow/SnowSparkle.hlsli"

cbuffer PhysicalSnowRender : register(b0)
{
	float CurrentTime;
	uint WaterPass;
	uint VisibleSegmentBase;
	uint ParticleCapacity;

	float MeltExpansion;
	float SnowOpacity;
	float SnowRoughness;
	float SnowTransmission;
	float SnowStretch;
	float SnowBrightness;
	float SnowDensity;
	float CameraDelta;

	uint SceneGammaTarget;
	float ViewportHeight;
	uint PowderStyle;
	uint DriftStyle;

	float SparkleStrength;
	float3 PhysicalSnowRenderPadding;
};

#include "PhysicalSnow/SnowPowder.hlsli"
static const uint PowderTuningMask = 4095u, PowderSizeMask = 1023u, DriftScaleMask = 2047u;
static const float PowderTuningUnit = .001, PowderSizeUnit = .02, PowderOpacityGain = 1.22;
static const float2 StretchSpeed = float2(28, 240);
// Different seed multipliers keep size, lighting and spin from varying in lockstep.
static const float PowderAngleSeed = 29.73, PowderSpinSeed = 67.57, PowderSizeSeed = 43.79;
static const float WispOpacitySeed = 89.1, PowderLightSeed = 43.39;
static const uint PowderSizeLoShift = 12u, PowderSizeHiShift = 22u;
static const uint DriftWispShift = 12u, DriftWispMask = 255u, DriftScaleShift = 20u, SkyFlakesShift = 31u;
static const float PuffRadiusBase = .96, PuffRadiusGrowth = .10;
static const float OpaquePowderMinRadius = 4.0f;
static const float2 WispSizeRange = float2(.75, 1.7), WispLengthRange = float2(3.0, 5.1), WispSweepSpeed = float2(12, 180);
static const float WispOpacityScale = .24, WispOpacityMinVariation = .7;
static const float PowderSpinRange = 6.0, WispBaseLength = 1.9, WispMaxStretch = 3.0, WispLengthGrowth = .7;
static const float DriftStretchReference = 1.95, DriftStretchMax = 1.35, WispMinOpacity = .4;
static const uint PowderAtlasIndex = STTileCount, WispAtlasIndex = 2u * STTileCount;
static const float4 PowderFallbackColor = float4(.945, .968, 1, 1);
static const float PowderDiffuseWeight = .88;
static const float2 PowderLightRange = float2(.76, 1.12);
static const float BirthGrowSeconds = 0.75f;
static const float MinimumFlakeRadiusPixels = 1.5f;
static const uint SnowAtlasColumns = 4u;
static const float SnowAtlasCellTexels = 32.0f;
static const float SnowAtlasMaxMip = 3.0f;
static const float SnowNormalTilt = 0.6f;
static const float SnowFadeSharpness = 10.0f;
static const float SnowStretchReferenceSpeed = 120.0f;
static const float SnowStretchMaximumScale = 4.0f;
static const float SnowPointLightMinimumShare = 0.5f;
static const float SnowAttachedSurfaceOffset = 0.1f;
static const float SnowAlphaClipThreshold = 1.0f / 255.0f;
static const uint SnowFlakeVerticesPerInstance = 6u;

struct VertexOutput
{
	float4 Position: SV_POSITION;
	float2 UV: TEXCOORD0;
	nointerpolation float Opacity: TEXCOORD1;
	float3 WorldPosition: TEXCOORD2;
	nointerpolation float3 Normal: TEXCOORD3;
	nointerpolation uint AtlasIndex: TEXCOORD4;
	nointerpolation float SurfacePhase: TEXCOORD5;
	nointerpolation float3 PointLights: TEXCOORD7;
	nointerpolation float DriftLife: TEXCOORD8;
	nointerpolation float3 AirborneFacet: TEXCOORD9;
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
	nointerpolation uint EyeIndex: TEXCOORD6;
#endif
};

#if defined(VSHADER)
#	if defined(TERMINAL_SNOW)
#		include "ScreenSpacePhysicalParticles/SnowTerminal.hlsli"
StructuredBuffer<SnowTerminal> TerminalSnow : register(t0);
#	else
StructuredBuffer<float4> PositionAge : register(t0);
StructuredBuffer<float4> VelocityLifetime : register(t1);
StructuredBuffer<float4> Appearance : register(t2);
StructuredBuffer<float4> ContactData : register(t4);
StructuredBuffer<uint> VisibleParticleIDs : register(t5);
#	endif
StructuredBuffer<float4> PointLightBuffer : register(t8);

void BuildSurfaceFrame(float3 normal, out float3 right, out float3 up)
{
	float3 reference = abs(normal.z) < SSPP_VERTICAL_REFERENCE ?
	                       float3(0.0f, 0.0f, 1.0f) :
	                       float3(0.0f, 1.0f, 0.0f);
	right = normalize(cross(reference, normal));
	up = cross(normal, right);
}

VertexOutput VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	uint localIndex, eye;
	SSPPUnpackInstance(instanceID, localIndex, eye);
#	if !defined(TERMINAL_SNOW)
	instanceID = vertexID / SnowFlakeVerticesPerInstance;
	const uint corners[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
	vertexID = corners[vertexID % SnowFlakeVerticesPerInstance];
#	endif
	VertexOutput output = (VertexOutput)0;
#	if defined(TERMINAL_SNOW)
	SnowTerminal snow = TerminalSnow[localIndex];
	output.PointLights = PointLightBuffer[localIndex].xyz;
	float4 positionAge = float4(snow.PositionBirth.xyz, max(CurrentTime - snow.PositionBirth.w, 0));
	float4 velocityLifetime = float4(0, 0, 0, snow.NormalLifetime.w);
	float4 appearance = snow.Appearance;
	const bool terminal = true;
	const bool attached = false;
	bool waterMelt = WaterPass != 0u;
	if (positionAge.w >= velocityLifetime.w) {
		output.Position = float4(0, 0, -1, 1);
		return output;
	}
#	else
	uint particleID = VisibleParticleIDs[VisibleSegmentBase + instanceID];
	if (particleID >= ParticleCapacity)
		return output;
	output.PointLights = PointLightBuffer[particleID].xyz;

	float4 positionAge = PositionAge[particleID];
	float4 velocityLifetime = VelocityLifetime[particleID];
	float4 appearance = Appearance[particleID];
	const bool waterMelt = false;
	const bool terminal = false;
	float4 contact = ContactData[particleID];
	bool attached = contact.w == SSPP_CONTACT_ATTACHED;
#	endif
	float life = saturate(positionAge.w / max(velocityLifetime.w, EPSILON_LIFETIME));
	float radius = max(appearance.x, 0.0f);
	float opacity = saturate(appearance.y);
	bool powder = appearance.w < STPowderScalarLimit;
	if (appearance.w < STOpaquePowderScalarLimit) {
		opacity = 1;
		radius = max(radius, OpaquePowderMinRadius);
	} else if (powder) {
		if (STGrainType(appearance.z) == 2u)
			radius *= PuffRadiusBase + PuffRadiusGrowth * life;
		opacity *= STPowderAlpha(positionAge.w, life);
	}
	// Leave contacts and ordinary snowfall alone.
	bool skyDrift = !terminal && !attached && appearance.w < STSkyDriftScalarLimit && appearance.w > STOpaquePowderScalarLimit && (DriftStyle >> SkyFlakesShift) != 0;
	bool wisp = skyDrift && STWisp(appearance.z, (DriftStyle >> DriftWispShift) & DriftWispMask);
	float PowderStretch = (DriftStyle & PowderTuningMask) * PowderTuningUnit;
	if (skyDrift) {
		float lo = ((PowderStyle >> PowderSizeLoShift) & PowderSizeMask) * PowderSizeUnit, hi = (PowderStyle >> PowderSizeHiShift) * PowderSizeUnit;
		float size = lerp(lo, hi, frac(appearance.z * PowderSizeSeed));
		float scale = ((DriftStyle >> DriftScaleShift) & DriftScaleMask) * PowderTuningUnit;
		if (STGrainType(appearance.z) == 2u)
			opacity /= STPuffOpacity;
		radius = scale * size;
		opacity = saturate(opacity * PowderOpacityGain);
		if (wisp) {
			radius = scale * clamp(size, WispSizeRange.x, WispSizeRange.y) * lerp(WispLengthRange.x, WispLengthRange.y, life);
			opacity *= WispOpacityScale * lerp(WispOpacityMinVariation, 1.0, frac(appearance.z * WispOpacitySeed));
		}
	}
	float3 quadRight;
	float3 quadUp;
	float angle = (powder ? frac(appearance.z * PowderAngleSeed) : appearance.z) * Math::TAU;
	if (powder && appearance.w >= STOpaquePowderScalarLimit)
		angle += positionAge.w * (frac(appearance.z * PowderSpinSeed) - .5) * PowderSpinRange;
	float sineValue;
	float cosineValue;
	sincos(angle, sineValue, cosineValue);
	output.Normal = normalize(float3(sineValue * SnowNormalTilt, cosineValue * SnowNormalTilt, 1.0f));

	if (terminal || attached) {
#	if defined(TERMINAL_SNOW)
		float3 normal = snow.NormalLifetime.xyz;
#	else
		float3 normal = contact.xyz;
#	endif
		normal = dot(normal, normal) > EPSILON_LENGTH_SQ_DEGENERATE ?
		             normalize(normal) :
		             float3(0.0f, 0.0f, 1.0f);
		BuildSurfaceFrame(normal, quadRight, quadUp);
		output.Normal = normal;
		if (waterMelt)
			radius *= lerp(1.0f, max(MeltExpansion, 1.0f), life * life);
		opacity *= terminal ? (1.0f - life) * (1.0f - life) : saturate((1.0f - life) * SnowFadeSharpness);
	} else {
		quadRight = mul(
			FrameBuffer::CameraViewInverse[eye],
			float4(1.0f, 0.0f, 0.0f, 0.0f))
		                .xyz;
		quadUp = mul(
			FrameBuffer::CameraViewInverse[eye],
			float4(0.0f, 1.0f, 0.0f, 0.0f))
		             .xyz;
		float birth = powder ? 1.0f : smoothstep(0.0f, BirthGrowSeconds, positionAge.w);
		radius *= birth;
		if (!powder) {
			if (SparkleStrength > 0)
				output.AirborneFacet = SnowSparkle::FacetNormal(appearance.z, positionAge.w);
			opacity *= birth * saturate((1.0f - life) * SnowFadeSharpness);
		}
		float depth = mul(FrameBuffer::CameraViewProj[eye], float4(positionAge.xyz - FrameBuffer::CameraPosAdjust[eye].xyz, 1.0f)).w;
		float radiusPixels = radius * abs(FrameBuffer::CameraProj[eye][1][1]) * 0.5f * ViewportHeight / max(depth, EPSILON_DIVISION_COARSE);
		float rasterScale = max(1.0f, MinimumFlakeRadiusPixels / max(radiusPixels, EPSILON_DIVISION_COARSE));
		radius *= rasterScale;
		opacity /= rasterScale * rasterScale;
	}

	float3 rotatedRight = quadRight * cosineValue + quadUp * sineValue;
	float3 rotatedUp = -quadRight * sineValue + quadUp * cosineValue;
#	if !defined(TERMINAL_SNOW)
	bool drifting = powder && appearance.w < STSkyDriftScalarLimit && appearance.w > STOpaquePowderScalarLimit;
	if (!attached && (drifting || (!powder && SnowStretch > 0))) {
		float3 velocity = velocityLifetime.xyz;
		float2 motion = float2(dot(velocity, quadRight), dot(velocity, quadUp));
		float speedSquared = dot(motion, motion);
		if (speedSquared > EPSILON_LENGTH_SQ_DEGENERATE) {
			float speed = sqrt(speedSquared);
			float3 axis = (quadRight * motion.x + quadUp * motion.y) / speed;
			float extension = drifting && !skyDrift ? PowderStretch * smoothstep(StretchSpeed.x, StretchSpeed.y, speed) : min(speed * SnowStretch / SnowStretchReferenceSpeed, radius * SnowStretchMaximumScale) / max(radius, EPSILON_DIVISION);
			if (wisp) {
				float sweep = smoothstep(WispSweepSpeed.x, WispSweepSpeed.y, speed);
				rotatedRight = axis * (WispBaseLength + min(WispMaxStretch, PowderStretch * sweep) + WispLengthGrowth * life);
				rotatedUp = (quadUp * motion.x - quadRight * motion.y) / speed;
				opacity *= lerp(WispMinOpacity, 1.0, sweep);
			} else {
				if (skyDrift)
					extension *= min(PowderStretch / DriftStretchReference, DriftStretchMax);
				rotatedRight += axis * (dot(rotatedRight, axis) * extension);
				rotatedUp += axis * (dot(rotatedUp, axis) * extension);
			}
		}
	}
#	endif
	float2 corner = GetProceduralQuadCorner(vertexID);
	float3 cameraRelative = positionAge.xyz - FrameBuffer::CameraPosAdjust[eye].xyz;
	if (attached)
		cameraRelative += output.Normal * SnowAttachedSurfaceOffset;
	float3 vertexPosition = cameraRelative +
	                        (rotatedRight * corner.x + rotatedUp * corner.y) * radius;
	output.Position = mul(
		FrameBuffer::CameraViewProj[eye],
		float4(vertexPosition, 1.0f));
	output.Opacity = opacity;
	output.UV = corner * 0.5f + 0.5f;
	output.WorldPosition = vertexPosition;
	output.AtlasIndex = powder ? PowderAtlasIndex : min((uint)(appearance.z * (float)(SnowAtlasColumns * SnowAtlasColumns)), SnowAtlasColumns * SnowAtlasColumns - 1u);
	if (skyDrift)
		output.AtlasIndex = wisp ? WispAtlasIndex : STDriftTile(appearance.z);
	output.DriftLife = life;
	output.SurfacePhase = powder ? appearance.z : ((terminal || attached) ? 1.0f : 0.0f);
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

#if defined(PSHADER)
float4 PSMain(VertexOutput input) :
	SV_TARGET
{
	uint eye = 0u;
#	if defined(VR)
	eye = input.EyeIndex;
#	endif
	float2 cell = float2(input.AtlasIndex % SnowAtlasColumns, (input.AtlasIndex % (SnowAtlasColumns * SnowAtlasColumns)) / SnowAtlasColumns);
	float2 uvDx = ddx(input.UV);
	float2 uvDy = ddy(input.UV);
	float footprintSquared = max(dot(uvDx, uvDx), dot(uvDy, uvDy)) * (SnowAtlasCellTexels * SnowAtlasCellTexels);
	float upperMip = ceil(clamp(0.5f * log2(max(footprintSquared, 1.0f)), 0.0f, SnowAtlasMaxMip));
	// Clamp only the border: trilinear filtering must stay inside the coarser sampled cell.
	float inset = exp2(upperMip) * (0.5f / SnowAtlasCellTexels);
	float2 localUV = clamp(input.UV, inset, 1.0f - inset);
	float2 cellStride = 1.0f / float2(SnowAtlasColumns, SnowAtlasColumns);
	float PowderLight = (PowderStyle & PowderTuningMask) * PowderTuningUnit;
	bool wisp = input.AtlasIndex == WispAtlasIndex;
	bool naturalPowder = input.AtlasIndex == PowderAtlasIndex;
	float4 flake = PowderFallbackColor;
	float coverage = 1;
	[branch] if (naturalPowder)
	{
		coverage = STPowderMask(input.UV * 2 - 1, input.SurfacePhase);
	}
	else if (wisp)
	{
		coverage = STWispMask(input.UV * 2 - 1, input.SurfacePhase, input.DriftLife);
	}
	else if (input.AtlasIndex < PowderAtlasIndex)
	{
		flake = SnowAtlas.SampleGrad(SnowAtlasSampler, (cell + localUV) * cellStride, uvDx * cellStride, uvDy * cellStride);
		coverage = saturate(saturate(flake.a * SSPP_SNOW_ATLAS_PEAK_ALPHA_INVERSE) * SnowDensity);
	}
	float alpha = coverage * input.Opacity * (naturalPowder ? 1.0 : SnowOpacity);
	clip(alpha - SnowAlphaClipThreshold);
	float3 normal = naturalPowder ? float3(0, 0, 1) : input.Normal;
	float3 lightDirection = SharedData::DirLightDirection.xyz;
	float diffuseWeight = naturalPowder ? PowderDiffuseWeight : lerp(abs(dot(normal, lightDirection)), 1.0f, SnowTransmission);
	float glint = 0;
	[branch] if (SparkleStrength > 0 && any(input.AirborneFacet))
	{
		float3 viewRay = normalize(input.WorldPosition);
		diffuseWeight *= SnowSparkle::ForwardScatter(viewRay, lightDirection, SparkleStrength);
		glint = SnowSparkle::FacetGlint(input.AirborneFacet, viewRay, lightDirection, SparkleStrength);
	}
#	if defined(IBL) || defined(SKYLIGHTING)
	float skylightVisibility = SSPPParticleLighting::SkylightVisibility(input.WorldPosition, normal);
#	endif
	float3 ambient = Color::Ambient(max(0.0f,
		0.5f * (SharedData::GetAmbient(normal) + SharedData::GetAmbient(-normal))));
#	if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		ambient = 0.5f * (SceneAmbient::ApplyIBL(ambient, normal, skylightVisibility, input.WorldPosition, true, false) +
							 SceneAmbient::ApplyIBL(ambient, -normal, skylightVisibility, input.WorldPosition, true, false));
#	endif
	float shadow = SSPPParticleLighting::DirectionalShadow(input.WorldPosition, eye);
	float3 directional = SceneSunlight::GetDirectionalLighting(input.WorldPosition, eye) * shadow;
	float3 albedo = Color::Albedo(Color::DiffuseToWorking(flake.rgb));
	float lightScale = naturalPowder ? PowderLight * lerp(PowderLightRange.x, PowderLightRange.y, frac(input.SurfacePhase * PowderLightSeed)) : SnowBrightness;
	float3 color = albedo * lightScale * (ambient + directional * diffuseWeight * SSPPColor::BRDFScale);
#	if defined(SKYLIGHTING)
	if (SceneAmbient::SkylightingAppliesToAmbient()) {
		float3 snowAlbedo = albedo * lightScale;
		float3 ambientPart = snowAlbedo * ambient;
		float3 skylitColor = ambientPart + snowAlbedo * directional * diffuseWeight * SSPPColor::BRDFScale;
		Skylighting::ApplySkylighting(skylitColor, ambientPart, snowAlbedo, skylightVisibility);
		color = skylitColor;
	}
#	endif
	color += lightScale * directional * glint * SSPPColor::BRDFScale;
	color += albedo * SnowBrightness * input.PointLights * lerp(SnowPointLightMinimumShare, 1.0f, SnowTransmission) * SSPPColor::BRDFScale;
	color = SSPPColor::ToSceneTarget(color, SceneGammaTarget);
	return float4(color, alpha);
}
#endif
