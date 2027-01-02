#include "Common/FrameBuffer.hlsli"

#include "Common/Math.hlsli"

#include "PhysicalBlood/PhysicalBloodCommon.hlsli"

#include "ScreenSpacePhysicalParticles/ProceduralQuad.hlsli"

#include "ScreenSpacePhysicalParticles/ParticleCulling.hlsli"

#include "ScreenSpacePhysicalParticles/Core/DeferredPixelOutput.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"

#if defined(VSHADER)
#	define VERTEX_LIGHTING
#	include "Common/ColorManagement.hlsli"
#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif
#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_PROBE_REGISTER t50
#		include "Skylighting/Skylighting.hlsli"
#	endif
#	include "Common/SceneAmbient.hlsli"

float4 PhysicalBloodAmbient(float3 position, float3 normal)
{
	float visibility = 1;
#	if defined(SKYLIGHTING)
	sh2 sky = Skylighting::Sample(position, normal);
	visibility = Skylighting::GetSkylightingDiffuse(sky, Skylighting::GetFadeOutFactor(position), normal);
#	endif
	float3 ambient = Color::Ambient(max(0.0f, SharedData::GetAmbient(normal)));
	ambient = SceneAmbient::ApplyIBL(ambient, normal, visibility, position, true, false);
	return float4(ambient, visibility);
}
#endif

#if defined(PSHADER)
#	if !defined(TRUE_PBR)
#		define TRUE_PBR 1
#	endif
#	include "Common/SharedData.hlsli"

#	include "Common/ColorManagement.hlsli"

#	include "ScreenSpacePhysicalParticles/BloodMaterial.hlsli"

#	include "Common/GBuffer.hlsli"

#	include "Common/MotionBlur.hlsli"

#	include "Common/Random.hlsli"

static const uint PBRFlags = 0u;

#	if defined(RIBBON_PASS)
Texture2D<float4> BloodRibbonTexture : register(t4);
#	endif
#	if defined(SPLAT_PASS)
#		include "Common/VR.hlsli"
Texture2D<float> SceneDepthCopy : register(t3);
Texture2D<float4> NormalRoughnessCopy : register(t5);
#	endif
Texture2D<float4> BloodDiffuseAtlas : register(t1);
Texture2D<float4> BloodNormalAtlas : register(t2);

SamplerState PhysicalBloodLinearSampler : register(s0);
SamplerState BloodAtlasSampler : register(s1);
#	define LinearSampler PhysicalBloodLinearSampler
#	include "Common/ShadowSampling.hlsli"

#	include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"
#	define SCENE_SUNLIGHT_SAMPLER BloodAtlasSampler
#	include "Common/SceneSunlight.hlsli"
#	include "ScreenSpacePhysicalParticles/ParticleLighting.hlsli"
#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif
#	if defined(SKYLIGHTING)
#		include "Skylighting/Skylighting.hlsli"
#	endif
#	include "Common/SceneAmbient.hlsli"
// FXC warns when the shared helpers' [branch] hints fold to constant conditions.
#	pragma warning(push)
#	pragma warning(disable: 3554)
#	include "Common/LightingEval.hlsli"
#	pragma warning(pop)

#endif

#if defined(VSHADER)
#	if defined(OWNED_SPLAT_STORAGE)
StructuredBuffer<PhysicalBloodOwnedSplat> OwnedSplats : register(t0);
StructuredBuffer<uint> OwnedSplatState : register(t1);
#	else
StructuredBuffer<float4> PositionAge : register(t0);
StructuredBuffer<float4> VelocityLifetime : register(t1);
StructuredBuffer<float4> Appearance : register(t2);
StructuredBuffer<uint> VisibleParticleIDs : register(t5);
#	endif
#endif

cbuffer PhysicalBloodSharedRender : register(b1)
{
	uint VisibleSegmentBase;
	uint ParticleCapacity;
	uint RenderClass;
	uint OwnedSplatCapacity;

	float CurrentTime;
	float SplatLifetime;
	uint OwnedSplatSegment;
	float DeltaTime;

	float RainAge;
	float3 PhysicalBloodRainPadding;
	float VelocityStretch;
	uint SceneGammaTarget;
	float2 PhysicalBloodRenderPadding;
};

static const float BLOOD_ATLAS_GRID_SIZE = 5.0f;
static const uint BLOOD_ATLAS_CELL_COUNT = 25u;
// Half a texel at mip 6, the last mip with one BC3 block per atlas cell.
static const float BLOOD_ATLAS_LOCAL_INSET = 1.0f / 8.0f;
static const float BLOOD_STILL_COVERAGE_CUTOFF = 0.5f;

#if defined(RIBBON_PASS)
#	define BLOOD_FLAT
#else
#	define BLOOD_FLAT nointerpolation
#endif
struct VertexOutput
{
	float4 Position: SV_POSITION;
	float2 UV: TEXCOORD0;
	BLOOD_FLAT float Life: TEXCOORD1;
	BLOOD_FLAT float Variation: TEXCOORD2;
	BLOOD_FLAT float Opacity: TEXCOORD3;
	float3 WorldPosition: TEXCOORD4;
	BLOOD_FLAT float3 SurfaceNormal: TEXCOORD5;
	BLOOD_FLAT float3 Tangent: TEXCOORD6;
	BLOOD_FLAT float3 Bitangent: TEXCOORD7;
	nointerpolation uint AtlasIndex: TEXCOORD8;
	float3 PreviousWorldPosition: TEXCOORD9;
	float4 AmbientVisibility: TEXCOORD11;
#if defined(RIBBON_PASS)
	nointerpolation uint RibbonStrand: TEXCOORD10;
#endif
#if defined(SPLAT_PASS)
	BLOOD_FLAT float DryFraction: TEXCOORD10;
	nointerpolation float3 SplatScale: TEXCOORD13;
#endif
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
	nointerpolation uint EyeIndex: TEXCOORD12;
#endif
};

#if defined(VSHADER) && defined(RIBBON_PASS)
#	include "PhysicalBlood/PhysicalBloodRibbon.hlsli"
#endif

#if defined(VSHADER) && defined(SPLAT_PASS)
static const float3 SPLAT_BOX_CORNERS[14] = {
	float3(-1.0f, 1.0f, 1.0f), float3(1.0f, 1.0f, 1.0f), float3(-1.0f, -1.0f, 1.0f), float3(1.0f, -1.0f, 1.0f),
	float3(1.0f, -1.0f, -1.0f), float3(1.0f, 1.0f, 1.0f), float3(1.0f, 1.0f, -1.0f), float3(-1.0f, 1.0f, 1.0f),
	float3(-1.0f, 1.0f, -1.0f), float3(-1.0f, -1.0f, 1.0f), float3(-1.0f, -1.0f, -1.0f), float3(1.0f, -1.0f, -1.0f),
	float3(-1.0f, 1.0f, -1.0f), float3(1.0f, 1.0f, -1.0f)
};
#endif

#if defined(VSHADER)
VertexOutput VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VertexOutput output = (VertexOutput)0;
	uint localIndex, eye;
	SSPPUnpackInstance(instanceID, localIndex, eye);
	float4 positionAge;
	float4 velocityLifetime;
	float4 appearance;
#	if defined(OWNED_SPLAT_STORAGE)
	uint oldestSerial = OwnedSplatState[1];
	uint firstSlot = oldestSerial % max(OwnedSplatCapacity, 1u);
	uint segmentOffset = OwnedSplatSegment == 0u ? 0u : OwnedSplatCapacity - firstSlot;
	uint physicalSlot = OwnedSplatSegment == 0u ? firstSlot + localIndex : localIndex;
	uint expectedSerial = oldestSerial + segmentOffset + localIndex;
	if (physicalSlot >= OwnedSplatCapacity) {
		output.Position = float4(2.0f, 2.0f, 2.0f, 1.0f);
		return output;
	}
	PhysicalBloodOwnedSplat splat = OwnedSplats[physicalSlot];
	float splatHalfDepth = max(8.0f, splat.Radius * 0.65f);
	float bound = length(float3(splat.Radius, splat.Radius * max(0.8f, splat.LongitudinalExtent), splatHalfDepth));
	if (!IsSphereVisible(splat.Position, bound)) {
		output.Position = float4(2, 2, 2, 1);
		return output;
	}
	float lifetime = max(SplatLifetime, EPSILON_LIFETIME_COARSE);
	bool rainExposed = PhysicalBloodRainExposed(splat);
	bool washedAway = rainExposed && (int)(expectedSerial - OwnedSplatState[5]) < 0;
	float effectiveAge = rainExposed ? PhysicalBloodRainAge(splat, CurrentTime, RainAge) :
	                                   max(CurrentTime - splat.SpawnTime, 0.0f);
	if (splat.Serial != expectedSerial + 1u ||
		!isfinite(effectiveAge) || washedAway || effectiveAge >= lifetime) {
		output.Position = float4(2.0f, 2.0f, 2.0f, 1.0f);
		return output;
	}
	positionAge = float4(splat.Position, max(CurrentTime - splat.SpawnTime, 0.0f));
	velocityLifetime = float4(0.0f, 0.0f, 0.0f, lifetime);
	appearance = float4(
		splat.Radius, splat.Opacity, splat.Variation, 1.0f);
#	else
	uint particleIndex = VisibleParticleIDs[VisibleSegmentBase + localIndex];
	positionAge = PositionAge[particleIndex];
	velocityLifetime = VelocityLifetime[particleIndex];
	appearance = Appearance[particleIndex];
#	endif
	float2 corner = GetProceduralQuadCorner(vertexID);

	float3 cameraRelative = positionAge.xyz - FrameBuffer::CameraPosAdjust[eye].xyz;
	float3 worldPosition = cameraRelative;
#	if defined(SPLAT_PASS)
	{
		float3 tangent = normalize(splat.Tangent);
		float3 bitangent = normalize(splat.Bitangent);
		float3 surfaceNormal = normalize(cross(tangent, bitangent));
		float splatSize = max(appearance.x * max(appearance.w, 0.0f), EPSILON_DIVISION_COARSEST);
		float longitudinalExtent = max(splat.LongitudinalExtent, 0.01f);
		float3 boxCorner = SPLAT_BOX_CORNERS[min(vertexID, 13u)];
		worldPosition += tangent * (boxCorner.x * splatSize) +
		                 bitangent * (boxCorner.y * splatSize * longitudinalExtent) +
		                 surfaceNormal * (boxCorner.z * splatHalfDepth);
		output.SurfaceNormal = surfaceNormal;
		output.Tangent = tangent;
		output.Bitangent = bitangent;
		output.SplatScale = float3(splatSize, splatSize * longitudinalExtent, splatHalfDepth);
	}
#	else
	{
		float3 viewRight = mul(
			FrameBuffer::CameraViewInverse[eye],
			float4(1.0f, 0.0f, 0.0f, 0.0f))
		                       .xyz;
		float3 viewUp = mul(
			FrameBuffer::CameraViewInverse[eye],
			float4(0.0f, 1.0f, 0.0f, 0.0f))
		                    .xyz;
		float speed = length(velocityLifetime.xyz);
		float3 viewDirection = cameraRelative *
		                       rsqrt(max(dot(cameraRelative, cameraRelative), EPSILON_LENGTH_SQ_DEGENERATE));
		float3 velocityDirection = speed > 0.01f ?
		                               velocityLifetime.xyz / speed :
		                               viewUp;
		float3 projectedVelocity = velocityDirection -
		                           viewDirection * dot(velocityDirection, viewDirection);
		float projectedLength = length(projectedVelocity);
		// Increasing atlas V points down the texture and therefore trails velocity.
		float3 stretchDirection = projectedLength > 0.01f ?
		                              -projectedVelocity / projectedLength :
		                              -viewUp;
		float3 sideDirection = cross(viewDirection, stretchDirection);
		float sideLength = length(sideDirection);
		if (sideLength < 0.01f)
			sideDirection = viewRight;
		else
			sideDirection /= sideLength;
		float stretch = lerp(1.0f, max(VelocityStretch, 1.0f), saturate(speed / 1200.0f));
		float3 facingNormal = normalize(cross(sideDirection, stretchDirection));
		if (dot(facingNormal, -viewDirection) < 0.0f) {
			sideDirection = -sideDirection;
			facingNormal = -facingNormal;
		}
		worldPosition += sideDirection * corner.x * appearance.x * rsqrt(stretch);
		worldPosition += stretchDirection * corner.y *
		                 appearance.x * stretch;
		output.SurfaceNormal = facingNormal;
		output.Tangent = sideDirection;
		output.Bitangent = stretchDirection;
	}
#	endif

	output.Position = mul(FrameBuffer::CameraViewProj[eye], float4(worldPosition, 1.0f));
#	if defined(SPLAT_PASS)
	output.WorldPosition = cameraRelative;
	output.AmbientVisibility = PhysicalBloodAmbient(cameraRelative, output.SurfaceNormal);
	output.PreviousWorldPosition = cameraRelative;
#	else
	output.WorldPosition = worldPosition;
	output.AmbientVisibility = PhysicalBloodAmbient(worldPosition, output.SurfaceNormal);
	output.PreviousWorldPosition = worldPosition + FrameBuffer::CameraPosAdjust[eye].xyz -
	                               FrameBuffer::CameraPreviousPosAdjust[eye].xyz -
	                               velocityLifetime.xyz * min(max(DeltaTime, 0.0f), max(positionAge.w, 0.0f));
#	endif
	output.UV = corner * 0.5f + 0.5f;
	output.Life = saturate(1.0f - positionAge.w / max(velocityLifetime.w, EPSILON_LIFETIME_COARSE));
#	if defined(SPLAT_PASS)
	output.DryFraction = PhysicalBloodDryFraction(positionAge.w, velocityLifetime.w);
	output.Life = saturate(1.0f - effectiveAge / velocityLifetime.w);
#	endif
	output.Variation = appearance.z;
	output.Opacity = appearance.y;
	output.AtlasIndex = min(
		(uint)(appearance.z * (float)BLOOD_ATLAS_CELL_COUNT),
		BLOOD_ATLAS_CELL_COUNT - 1u);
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
float3 GetPhysicalBloodNormal(
	float3 surfaceTangent,
	float3 surfaceBitangent,
	float3 surfaceNormal,
	float3 worldPosition,
	float3 encodedNormal)
{
	float3 detail = encodedNormal * 2 - 1;
	float3 normal = normalize(surfaceTangent * detail.x + surfaceBitangent * detail.y + surfaceNormal * detail.z);
	return dot(normal, -worldPosition) < 0 ? -normal : normal;
}
#endif

#if defined(PSHADER)
PixelOutput PSMain(VertexOutput input)
{
	uint eye = 0u;
#	if defined(VR)
	eye = input.EyeIndex;
#	endif
	float3 shadingPosition = input.WorldPosition;
	float3 previousPosition = input.PreviousWorldPosition;
	float3 surfaceNormal = input.SurfaceNormal;
	float3 surfaceTangent = input.Tangent;
	float3 surfaceBitangent = input.Bitangent;
	float2 sampleUV = input.UV;
	float2 sampleDx = ddx(sampleUV);
	float2 sampleDy = ddy(sampleUV);
	float projectionFade = 1.0f;
	float reliefAmbient = 1.0f;
#	if defined(SPLAT_PASS)
	{
		uint2 pixelCoord = uint2(input.Position.xy);
		float sceneDepth = SceneDepthCopy.Load(int3(pixelCoord, 0));
		if (sceneDepth == FrameBuffer::FarPlaneDepth())
			discard;
		float2 screenUV = input.Position.xy * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
#		if defined(VR)
		screenUV = Stereo::ConvertFromStereoUV(screenUV, eye);
#		endif
		float4 scenePosWS = float4(2.0f * float2(screenUV.x, -screenUV.y + 1.0f) - 1.0f, sceneDepth, 1.0f);
		scenePosWS = mul(FrameBuffer::CameraViewProjInverse[eye], scenePosWS);
		shadingPosition = scenePosWS.xyz / scenePosWS.w;
		previousPosition = shadingPosition + FrameBuffer::CameraPosAdjust[eye].xyz -
		                   FrameBuffer::CameraPreviousPosAdjust[eye].xyz;
		float3 delta = shadingPosition - input.WorldPosition;
		float normalOffset = dot(delta, input.SurfaceNormal);
		float3 localCoord = float3(
			dot(delta, input.Tangent) / input.SplatScale.x,
			dot(delta, input.Bitangent) / input.SplatScale.y,
			normalOffset / input.SplatScale.z);
		float2 baseUV = localCoord.xy * 0.5f + 0.5f;
		// Compute derivatives before discarding so depth silhouettes do not distort gradients.
		sampleDx = ddx(baseUV);
		sampleDy = ddy(baseUV);
		if (any(abs(localCoord) > 1.0f) || normalOffset > 5.0f)
			discard;
		float3 sceneNormalVS = GBuffer::DecodeNormal(NormalRoughnessCopy.Load(int3(pixelCoord, 0)).xy);
		float3 sceneNormalWS = normalize(mul(FrameBuffer::CameraViewInverse[eye], float4(sceneNormalVS, 0.0f)).xyz);
		float normalAlignment = dot(sceneNormalWS, input.SurfaceNormal);
		float depthFade = 1.0f - smoothstep(0.65f, 1.0f, abs(localCoord.z));
		float angleFade = smoothstep(0.15f, 0.45f, normalAlignment);
		projectionFade = depthFade * angleFade;
		if (projectionFade <= (1.0f / 255.0f))
			discard;
		float2 slope = float2(dot(sceneNormalWS, input.Tangent), dot(sceneNormalWS, input.Bitangent));
		sampleUV = saturate(baseUV - slope * 0.045f);
		reliefAmbient = lerp(0.78f, 1.0f, smoothstep(0.35f, 0.95f, normalAlignment));
		surfaceNormal = sceneNormalWS;
		float3 projectedTangent = input.Tangent - sceneNormalWS * dot(input.Tangent, sceneNormalWS);
		float tangentLengthSq = dot(projectedTangent, projectedTangent);
		surfaceTangent = tangentLengthSq > EPSILON_LENGTH_SQ_DEGENERATE_COARSE ? projectedTangent * rsqrt(tangentLengthSq) : input.Tangent;
		surfaceBitangent = normalize(cross(sceneNormalWS, surfaceTangent));
	}
#	endif
	float2 atlasCell = float2(
		input.AtlasIndex % 5u,
		input.AtlasIndex / 5u);
	float2 localUV = clamp(
		saturate(sampleUV),
		BLOOD_ATLAS_LOCAL_INSET,
		1.0f - BLOOD_ATLAS_LOCAL_INSET);
	float2 atlasUV = (atlasCell + localUV) / BLOOD_ATLAS_GRID_SIZE;
	float2 atlasDx = sampleDx / BLOOD_ATLAS_GRID_SIZE;
	float2 atlasDy = sampleDy / BLOOD_ATLAS_GRID_SIZE;
#	if defined(SPLAT_PASS)
	atlasDx *= min(1.0f, (0.25f / BLOOD_ATLAS_GRID_SIZE) / max(length(atlasDx), EPSILON_DIVISION));
	atlasDy *= min(1.0f, (0.25f / BLOOD_ATLAS_GRID_SIZE) / max(length(atlasDy), EPSILON_DIVISION));
#	endif
	float4 diffuseSample, normalSample;
#	if defined(RIBBON_PASS)
	[branch] if (input.RibbonStrand != 0u)
	{
		float2 ribbonUV = float2(1 - abs(frac(input.UV.x * .5f) * 2 - 1), lerp(.39f, .59f, input.UV.y));
		float4 detail = BloodRibbonTexture.SampleGrad(BloodAtlasSampler, ribbonUV, ddx(ribbonUV), ddy(ribbonUV));
		float2 materialUV = float2(ribbonUV.x, input.UV.y);
		atlasUV = (float2(PhysicalBloodRoundAtlasIndex % 5u, PhysicalBloodRoundAtlasIndex / 5u) +
					  lerp(.25f, .75f, materialUV)) /
		          BLOOD_ATLAS_GRID_SIZE;
		atlasDx = ddx(atlasUV);
		atlasDy = ddy(atlasUV);
		float3 pigment = BloodDiffuseAtlas.SampleGrad(BloodAtlasSampler, atlasUV, atlasDx, atlasDy).rgb;
		float across = input.UV.y * 2 - 1;
		float aa = fwidth(across);
		diffuseSample = float4(pigment, detail.a *
											(1 - smoothstep(1 - aa, 1 + aa, abs(across))));
	}
	else
#	endif
	{
		diffuseSample = BloodDiffuseAtlas.SampleGrad(BloodAtlasSampler, atlasUV, atlasDx, atlasDy);
	}
	float mask = saturate(diffuseSample.a);
#	if defined(AIRBORNE_PASS)
	float lifeFade = smoothstep(0.0f, 0.18f, input.Life);
#	else
	float lifeFade = smoothstep(0.0f, 0.08f, input.Life);
#	endif
	float alpha = saturate(mask * lifeFade * input.Opacity * projectionFade);
	clip(alpha - (1.0f / 255.0f));
#	if !defined(SPLAT_PASS)
	// FrameCount stays 0 without temporal anti-aliasing: nothing averages the noise then, and it would stand as holes in the drop
	float coverageNoise = SharedData::FrameCount != 0u ? Random::InterleavedGradientNoise(input.Position.xy, SharedData::FrameCount) :
	                                                     BLOOD_STILL_COVERAGE_CUTOFF * input.Opacity;
	if (coverageNoise >= alpha)
		discard;
#	endif
	normalSample = BloodNormalAtlas.SampleGrad(BloodAtlasSampler, atlasUV, atlasDx, atlasDy);
	float dry = 0;
#	if defined(SPLAT_PASS)
	dry = input.DryFraction;
#	endif
	float3 normal = GetPhysicalBloodNormal(surfaceTangent, surfaceBitangent, surfaceNormal, shadingPosition, normalSample.rgb);
	float3 toCamera = -shadingPosition;
	float3 viewDirection = toCamera * rsqrt(max(dot(toCamera, toCamera), EPSILON_LENGTH_SQ_DEGENERATE));
	float3 lightDirection = SharedData::DirLightDirection.xyz;
	float NdotL = saturate(dot(normal, lightDirection));

	float roughness = PhysicalBloodRoughness(dry);
	MaterialProperties material = (MaterialProperties)0;
	material.BaseColor = PhysicalBloodColor(diffuseSample.rgb) * reliefAmbient;
	material.Roughness = roughness;
	material.F0 = PhysicalBloodF0;
	material.DirectSpecularEnergyCompensation = BRDF::GGXEnergyCompensation(roughness, PBR::GetDirectSpecularNdotV(dot(normal, viewDirection)), material.F0);
	material.AO = 1.0f;

	DirectLightingOutput directLighting = (DirectLightingOutput)0;
	[branch] if (NdotL > 0.0f)
	{
		float directionalShadow = SSPPParticleLighting::DirectionalShadow(shadingPosition, eye);
		DirectContext directContext = CreateDirectLightingContext(
			normal, normal, surfaceNormal, viewDirection, viewDirection,
			lightDirection, lightDirection, SceneSunlight::GetDirectionalLighting(shadingPosition, eye),
			directionalShadow, directionalShadow);
		float3x3 tbnTr = float3x3(surfaceTangent, surfaceBitangent, surfaceNormal);
		EvaluateLighting(directContext, material, tbnTr, sampleUV,
			sampleDx, sampleDy, directLighting);
	}

	IndirectContext indirectContext = CreateIndirectLightingContext(
		normal, surfaceNormal, viewDirection);
	IndirectLobeWeights indirectLobes;
	PBR::GetIndirectLobeWeights(indirectLobes, indirectContext, material);
	float3 outputAlbedo = indirectLobes.diffuse * Color::PBRLightingScale;
	float3 ambientPart = input.AmbientVisibility.rgb * outputAlbedo * reliefAmbient;
	float3 directDiffuse = directLighting.diffuse * material.BaseColor *
	                       Color::PBRLightingScale;
	float3 diffuse = ambientPart + directDiffuse;
#	if defined(SKYLIGHTING)
	if (SceneAmbient::SkylightingAppliesToAmbient())
		Skylighting::ApplySkylighting(diffuse, ambientPart, outputAlbedo, input.AmbientVisibility.a);
#	endif
	float3 viewNormal = normalize(FrameBuffer::WorldToView(normal, false, eye));

#	if defined(SPLAT_PASS)
	float outAlpha = alpha;
#	else
	float outAlpha = 1.0f;
#	endif
	PixelOutput output;
	output.Diffuse = float4(SSPPColor::ToSceneTarget(diffuse, SceneGammaTarget), outAlpha);
	output.MotionVectors = float4(MotionBlur::GetSSMotionVector(
									  float4(shadingPosition, 1.0f),
									  float4(previousPosition, 1.0f), eye),
		0.0f, 1.0f);
	output.NormalGlossiness = float4(
		GBuffer::EncodeNormal(viewNormal), saturate(1.0f - roughness), outAlpha);
	output.Albedo = float4(outputAlbedo, outAlpha);
	output.Specular = float4(directLighting.specular * Color::PBRLightingScale, outAlpha);
	output.Reflectance = float4(indirectLobes.specular, outAlpha);
	// Masks.z is the ambient contribution already multiplied by outputAlbedo.
	output.Masks = float4(0.0f, 0.0f, Color::RGBToYCoCg(ambientPart).x, outAlpha);
	output.Masks2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
	return output;
}
#endif
